using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class Ps1PreservationCodeGenTests
{
    private static IrValue F(int register) => IrValue.Register($"f{register}");

    private static IrCall Pair(int destination) =>
        new($"f{destination}", "PPC_PsMerge00", [F(8), F(9)]);

    private static IrCall ReadPair(int source) => new("f7", "PPC_PsMr", [F(source)]);

    private static IrCall ReadMovedPs1() => new("f10", "PPC_PsMerge11", [F(7), F(7)]);

    private static string MovedPs1(int source) => $"PpcExtendedPs1{{fpr_ps1_{source}}}.Value()";

    private static string Repacked(int fpr) =>
        $"PpcPackPairedInline(PpcNarrowPairedOperandInline(f{fpr}.d), fpr_ps1_{fpr})";

    private static string Emit(params IrInstruction[] instructions) =>
        EmitBlocks([new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);

    private static string EmitBlocks(IrBasicBlock[] blocks, bool elideSpills = false)
    {
        var function = new IrFunction("mixed_fpr", "entry", blocks);
        var types = Enumerable.Range(0, 32).ToDictionary(i => $"f{i}", _ => (ValueRepresentation)ValueRepresentation.Float64);
        return new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(types), enableLeafAbiSpillElision: elideSpills);
    }

    [Fact]
    public void TranslatedMovesDistinguishDestinationLaneFromSourceLane()
    {
        const uint entry = 0x80001000u;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry,      0xe0230000u), // psq_l f1,0(r3),0,0
            (entry + 4,  0xe0430008u), // psq_l f2,8(r3),0,0
            (entry + 8,  0xfc201090u), // fmr f1,f2
            (entry + 12, 0xd8230010u), // stfd f1,16(r3)
            (entry + 16, 0xf0230018u), // psq_st f1,24(r3),0,0
            (entry + 20, 0xc8230020u), // lfd f1,32(r3)
            (entry + 24, 0xfc200850u), // fneg f1,f1
            (entry + 28, 0x10800890u), // ps_mr f4,f1
            (entry + 32, 0xf0830028u), // psq_st f4,40(r3),0,0
            (entry + 36, 0xd8230030u), // stfd f1,48(r3)
            (entry + 40, 0x4e800020u));
        var code = new FunctionTranslator(image).Translate(entry, new TranslationOptions("mixed_fpr")).CxxCode;

        Assert.Contains("fpr_ps1_1 = PpcGetPs1Inline(", code);
        Assert.Contains("PpcPackPairedInline(PpcGetPs0Inline(", code);
        Assert.Contains("PPC_PsToScalarInline(", code);
        Assert.Contains(MovedPs1(1), code);
        Assert.DoesNotContain("fpr_ps1_2", code);
    }

    [Theory]
    [InlineData("fmr")]
    [InlineData("fneg")]
    [InlineData("fabs")]
    [InlineData("fsel")]
    [InlineData("add")]
    [InlineData("fdiv")]
    [InlineData("fmadd")]
    [InlineData("frsqrte")]
    [InlineData("lfd")]
    public void ScalarWritesKeepDestinationPs1AndLeaveScalarConsumersAtFullPrecision(string op)
    {
        IrInstruction write = op switch
        {
            "fmr" => new IrAssign("f5", F(3)),
            "fsel" => new IrCall("f5", "PPC_Fsel", [F(1), F(2), F(3)]),
            "fmadd" => new IrCall("f5", "PPC_Fmadd", [F(1), F(2), F(3)]),
            "frsqrte" => new IrCall("f5", "PPC_Frsqrte", [F(1)]),
            "lfd" => new IrLoad("f5", new IrAddress("r3", 0), 8),
            _ => new IrBinary("f5", F(5), op is "fneg" or "fabs" ? IrValue.Imm(0) : F(2), op)
        };
        var code = Emit(Pair(5), write, ReadPair(5), ReadMovedPs1(), new IrBinary("f6", F(5), F(2), "add"));

        Assert.Contains("fpr_ps1_5 = PpcGetPs1Inline(f5.d);", code);
        if (op is "fmr" or "fneg" or "fabs")
            Assert.Contains(Repacked(5), code);
        else
            Assert.Contains(MovedPs1(5), code);
        Assert.Contains("f6.d = PpcFaddInline(f5.d, f2.d);", code);
        Assert.Equal(1, code.Split("fpr_ps1_5 = ").Length - 1);
    }

    [Fact]
    public void PackedMoveUsesTheOriginalDestinationLaneEvenWithNativePairLocals()
    {
        var code = Emit(Pair(5), Pair(6), new IrAssign("f5", F(6)),
            new IrCall("f7", "PPC_PsAdd", [F(5), F(6)]));

        Assert.Contains("fpr_ps1_5 = PpcGetPs1Inline(fpr_pair_5);", code);
        Assert.Contains("PpcPackPairedInline(PpcGetPs0Inline(PpcM128ToPsInline(fpr_pair_6)), fpr_ps1_5)", code);
        Assert.DoesNotContain("fpr_pair_5 = fpr_pair_6;", code);
    }

    [Fact]
    public void NativeRoundedSignChangeCannotSplatTheNewSignIntoBothLanes()
    {
        var code = Emit(new IrBinary("f5", F(1), IrValue.Imm(0), "frsp"),
            new IrBinary("f5", F(5), IrValue.Imm(0), "fneg"),
            new IrCall("f7", "PPC_PsAdd", [F(5), F(3)]));

        Assert.Contains("fpr_ps1_5 = fpr_single_5;", code);
        Assert.Contains("PpcPackPairedInline(PpcNarrowPairedOperandInline(static_cast<double>(fpr_single_5)), fpr_ps1_5)", code);
        Assert.DoesNotContain("PpcSplatPairInline(fpr_single_5)", code);
    }

    [Fact]
    public void SingleAndPairedOverwritesEndThePreviousLaneLifetime()
    {
        foreach (var full in new IrInstruction[]
                 {
                     new IrLoad("f5", new IrAddress("r3", 0), 4),
                     new IrBinary("f5", F(5), IrValue.Imm(0), "frsp"),
                     new IrCall("f5", "PPC_Fadds", [F(3), F(4)]),
                     new IrCall("f5", "PPC_Fres", [F(3)]),
                     new IrCall("f5", "PPC_PsMr", [F(3)])
                 })
        {
            var code = Emit(Pair(5), new IrLoad("f5", new IrAddress("r4", 0), 8), full, ReadPair(5));
            Assert.DoesNotContain("fpr_ps1_5", code);
        }
    }

    [Fact]
    public void DifferentDefinitionsMeetAcrossBothArmsWithoutSplattingAtTheJoin()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [new IrBranch("beq", "pair", "single")]),
            new IrBasicBlock("pair", [Pair(5), new IrJump("merge")]),
            new IrBasicBlock("single", [new IrLoad("f5", new IrAddress("r3", 0), 4), new IrJump("merge")]),
            new IrBasicBlock("merge", [ReadPair(5), new IrReturn(null)])
        ]);

        Assert.Contains("fpr_ps1_5 = PpcGetPs1Inline(f5.d);", code);
        Assert.Contains("fpr_ps1_5 = PpcNarrowPairedOperandInline(f5.d);", code);
        Assert.Contains(Repacked(5), code);
    }

    [Fact]
    public void SelfLoopDoesNotNarrowADoubleOnTheBackedge()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [Pair(5), new IrJump("loop")]),
            new IrBasicBlock("loop", [ReadPair(5), ReadMovedPs1(), new IrLoad("f5", new IrAddress("r3", 0), 8),
                new IrBranch("beq", "loop", "exit")]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);
        Assert.Contains(MovedPs1(5), code);
        Assert.DoesNotContain("f5.d = PPC_PsFromScalarInline(f5.d);", code);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void NonvolatilePs1SurvivesCallsButUnknownVolatileLanesDoNot(bool indirect)
    {
        IrInstruction call = indirect ? new IrIndirectCall("", IrValue.Register("ctr"), [])
            : new IrCall("", "func_80002000", []);
        var code = Emit(Pair(5), Pair(15), call, new IrAssign("f5", F(3)),
            new IrAssign("f15", F(3)), ReadPair(5), ReadPair(15));
        Assert.Contains(Repacked(15), code);
        Assert.DoesNotContain("fpr_ps1_5", code);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void AStackPairFollowedByLfdStillDefinesTheObservedPs1(bool elideSpills)
    {
        var code = EmitBlocks([new IrBasicBlock("entry", [
            new IrStore(new IrAddress("r1", 56), F(31), 8),
            new IrBinary("save", IrValue.Register("r1"), IrValue.Imm(64), "add"),
            new IrCall("", "PPC_PsqSt", [IrValue.Register("save"), F(31), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrBinary("restore", IrValue.Register("r1"), IrValue.Imm(64), "add"),
            new IrCall("f31", "PPC_PsqL", [IrValue.Register("restore"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrLoad("f31", new IrAddress("r1", 56), 8),
            ReadPair(31), ReadMovedPs1(), new IrReturn(null)
        ])], elideSpills);

        Assert.Contains("fpr_ps1_31 = PpcGetPs1Inline(f31.d);", code);
        Assert.Contains(MovedPs1(31), code);
    }

    [Fact]
    public void MixedExtendedMoveSplitsAnUntouchedPackedInputOnItsOwnEdge()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [new IrBranch("beq", "write", "keep")]),
            new IrBasicBlock("write", [new IrLoad("f3", new IrAddress("r3", 0), 8),
                new IrCall("f5", "PPC_PsMerge00", [F(3), F(3)]), new IrJump("join")]),
            new IrBasicBlock("keep", [new IrJump("join")]),
            new IrBasicBlock("join", [ReadPair(5), ReadMovedPs1(), new IrReturn(null)])
        ]);

        var capture = code.IndexOf("fpr_ps1_5 = PpcGetPs1Inline(f5.d);", StringComparison.Ordinal);
        var split = code.IndexOf("f5.d = PPC_PsToScalarInline(f5.d);", StringComparison.Ordinal);
        Assert.True(capture >= 0 && split > capture, code);
        Assert.Contains("PpcRoundPs0Inline(f5.d)", code);
        Assert.Contains(MovedPs1(5), code);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void PairedArgumentsStayPackedOnlyWhenTheGuestCanReadThem(bool readsPair)
    {
        var callee = new IrFunction("callee", "entry", [new IrBasicBlock("entry", [
            new IrCall("f2", "PPC_PsMr", [F(readsPair ? 7 : 6)]), new IrReturn(null)
        ])]);
        var contracts = new Dictionary<uint, GuestAbiContract> { [0x80002000] = GuestAbiContractAnalyzer.Analyze(callee) };
        var caller = new IrFunction("caller", "entry", [
            new IrBasicBlock("entry", [new IrLoad("f3", new IrAddress("r3", 0), 8),
                new IrLoad("f4", new IrAddress("r3", 8), 8),
                new IrCall("f7", "PPC_PsMerge00", [F(3), F(4)]), new IrJump("call")]),
            new IrBasicBlock("call", [new IrCall("", "func_80002000", [F(6), F(7)]), new IrReturn(null)])
        ]);
        var code = new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(caller),
            new FunctionAbiClassification(caller.Name, ValueRepresentation.Void), new RepresentationEnvironment(),
            guestAbiContracts: contracts);
        Assert.Equal(readsPair, code.Contains("PPC_PsMerge00Inline("));
        Assert.Equal(!readsPair, code.Contains("PpcRoundPs0Inline("));
    }

    [Fact]
    public void PairedGuestArgumentKeepsItsSecondLaneThroughFmr()
    {
        var code = Emit(new IrLoad("f3", new IrAddress("r3", 0), 8),
            new IrCall("f7", "PPC_PsMerge00", [F(3), F(3)]), Pair(6),
            new IrAssign("f7", F(6)), new IrCall("", "func_80002000", [F(7)]));
        Assert.Contains("PPC_PsMerge00Inline(", code);
        Assert.Contains("PpcPackPairedInline(PpcGetPs0Inline(", code);
        Assert.Contains(", fpr_ps1_7)", code);
    }

    private sealed class ScalarInputAbi : IGuestFunctionAbiProvider
    {
        public bool TryGetGuestFunctionAbi(string target, out GuestFunctionAbi abi)
        {
            abi = new GuestFunctionAbi(scalarFloatArgumentRegisters: ["f5"]);
            return target == "func_80001000";
        }
    }

    [Theory]
    [InlineData(true, 1)]
    [InlineData(false, 5)]
    public void MixedExtendedMoveLeavesScalarInputsIntact(bool afterCall, int register)
    {
        var entry = new List<IrInstruction>();
        if (afterCall) entry.Add(new IrCall("", "func_80002000", []));
        entry.Add(new IrBranch("beq", "write", "keep"));
        var body = new IrFunction("mixed_fpr", "entry", [
            new IrBasicBlock("entry", entry),
            new IrBasicBlock("write", [new IrLoad("f3", new IrAddress("r3", 0), 8),
                new IrCall($"f{register}", "PPC_PsMerge00", [F(3), F(3)]), new IrJump("join")]),
            new IrBasicBlock("keep", [new IrJump("join")]),
            new IrBasicBlock("join", [new IrStore(new IrAddress("r3", 8), F(register), 8),
                ReadPair(register), ReadMovedPs1(), new IrReturn(null)])
        ]);
        var code = new CxxLinearCodeGenerator(new ScalarInputAbi()).Emit(0x80001000, new SsaTransformer().Convert(body),
            new FunctionAbiClassification(body.Name, ValueRepresentation.Void), new RepresentationEnvironment());
        Assert.Contains($"fpr_ps1_{register} = PpcNarrowPairedOperandInline(", code);
        Assert.DoesNotContain($"fpr_ps1_{register} = PpcGetPs1Inline(", code);
        Assert.Contains(MovedPs1(register), code);
    }

    [Fact]
    public void PairedComparisonsReadBothExtendedLanesWithoutFloatConversion()
    {
        var code = Emit(new IrLoad("f3", new IrAddress("r3", 0), 8),
            new IrLoad("f4", new IrAddress("r3", 8), 8),
            new IrCall("f5", "PPC_PsMerge00", [F(3), F(4)]),
            new IrCall("f6", "PPC_PsMerge00", [F(4), F(3)]),
            new IrCall("", "PPC_PsCmpo0", [IrValue.Imm(0), F(5), F(6)]),
            new IrCall("", "PPC_PsCmpu1", [IrValue.Imm(1), F(5), F(6)]));
        Assert.Contains(", f5.d, f6.d);", code);
        Assert.Contains($", {MovedPs1(5)}, {MovedPs1(6)});", code);
        Assert.DoesNotContain("PpcNarrowPairedOperandInline(", code);
    }

    [Fact]
    public void ExtendedSumFlagsReadTheArithmeticLaneWhileTheCopyKeepsItsExponent()
    {
        var code = Emit(new IrLoad("f5", new IrAddress("r3", 0), 8),
            new IrCall("f5", "PPC_PsSum1", [F(3), F(4), F(5)]),
            new IrCall("", "PPC_PsSetResultFlags", [IrValue.Imm(1), F(5)]),
            new IrStore(new IrAddress("r3", 8), F(5), 8));

        Assert.Contains("PpcRoundPs0Inline<true>(f5.d)", code);
        Assert.Contains("fpr_ps1_5 = PpcExtendedPs1{PpcPsSumLaneInline(", code);
        Assert.Contains($"PPC_SetResultFlags(1, {MovedPs1(5)});", code);
        Assert.DoesNotContain("PPC_PsToScalarInline(f5.d)", code);
    }

    [Theory]
    [InlineData("PPC_PsRes", "PpcApproximateReciprocalInline", "ReciprocalInput")]
    [InlineData("PPC_PsRsqrte", "PpcApproximateReciprocalSquareRootInline", "RsqrteInput")]
    public void ExtendedEstimatesTruncateAfterTheLookup(string target, string estimate, string input)
    {
        var code = Emit(new IrLoad("f5", new IrAddress("r3", 0), 8),
            new IrCall("f5", "PPC_PsMerge00", [F(5), F(5)]),
            new IrCall("f7", target, [F(5)]), ReadMovedPs1());

        Assert.Contains($"PpcTruncatePsLaneInline({estimate}(f5.d))", code);
        Assert.Contains($"{estimate}(PpcExtendedPs1{{fpr_ps1_5}}.{input}())", code);
        Assert.Contains(MovedPs1(7), code);
        Assert.DoesNotContain("PPC_PsFromScalarInline(", code);
    }

    [Fact]
    public void DoubleLoadIsNotAnIncomingPackedArgument()
    {
        var code = Emit(new IrLoad("f5", new IrAddress("r3", 0), 8), ReadPair(5),
            new IrBinary("f6", F(5), F(2), "add"));
        Assert.Contains("f7.d = PpcRoundPs0Inline(f5.d);", code);
        Assert.Contains("f6.d = PpcFaddInline(f5.d, f2.d);", code);
        Assert.DoesNotContain("fpr_ps1_5", code);
    }

    [Theory]
    [InlineData("PPC_Stfiwx")]
    [InlineData("PPC_Mtfsf")]
    public void LowWordReadsUsePs0BitsAndLeaveBothLanesAvailable(string target)
    {
        var code = Emit(Pair(5), new IrCall("", target, [IrValue.Imm(0), F(5)]), ReadPair(5));
        Assert.Contains($"{target}(0, PPC_PsToScalarInline(f5.d));", code);
        Assert.Contains("PpcSetPairedFprInline(f7, f5.d);", code);
    }

    [Fact]
    public void MixedJoinRetainsTheDoubleUntilAPairedRead()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [Pair(5), new IrBranch("beq", "overwrite", "merge")]),
            new IrBasicBlock("overwrite", [new IrLoad("f5", new IrAddress("r3", 0), 8), new IrJump("merge")]),
            new IrBasicBlock("merge", [ReadPair(5), ReadMovedPs1(), new IrBinary("f6", F(5), F(2), "add"), new IrReturn(null)])
        ]);

        Assert.Contains("f5.d = PPC_PsToScalarInline(f5.d);", code);
        Assert.Contains(MovedPs1(5), code);
        Assert.Contains("f6.d = PpcFaddInline(f5.d, f2.d);", code);
        Assert.DoesNotContain("f5.d = PPC_PsFromScalarInline(", code);
    }

    [Fact]
    public void LoopKeepsAPairThatOnlyOneCaseLoads()
    {
        // skinning code loads its matrix in one case of a switch and uses it in the next pass.
        var code = EmitBlocks([
            new IrBasicBlock("entry", [new IrJump("loop")]),
            new IrBasicBlock("loop", [new IrBranch("beq", "load", "use")]),
            new IrBasicBlock("load", [Pair(31), new IrJump("loop")]),
            new IrBasicBlock("use", [ReadPair(31), new IrBranch("beq", "loop", "exit")]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);

        Assert.Contains("fpr_ps1_31 = PpcGetPs1Inline(f31.d);", code);
        Assert.Contains("fpr_ps1_31 = PpcNarrowPairedOperandInline(f31.d);", code);
        Assert.Contains($"PpcSetPairedFprInline(f7, {Repacked(31)});", code);
        Assert.DoesNotContain("PPC_PsFromScalarInline(f31.d)", code);
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void APathWithoutAPairFillsBothLanesWithItsOwnValue(bool emptyArm)
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [new IrLoad("f5", new IrAddress("r3", 0), 8),
                new IrBranch("beq", "pair", emptyArm ? "merge" : "other")]),
            new IrBasicBlock("pair", [Pair(5), new IrJump("merge")]),
            .. emptyArm ? Array.Empty<IrBasicBlock>()
                : [new IrBasicBlock("other", [new IrLoad("f5", new IrAddress("r4", 0), 8), new IrJump("merge")])],
            new IrBasicBlock("merge", [ReadPair(5), ReadMovedPs1(), new IrReturn(null)])
        ]);

        Assert.Equal(1, code.Split("fpr_ps1_5 = PpcNarrowPairedOperandInline(f5.d);").Length - 1);
        Assert.Contains(MovedPs1(5), code);
    }

    [Fact]
    public void ACallInOneArmFillsTheLaneItMayHaveChanged()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [Pair(5), new IrLoad("f5", new IrAddress("r3", 0), 8),
                new IrBranch("beq", "call", "merge")]),
            new IrBasicBlock("call", [new IrCall("", "func_80002000", []), new IrJump("merge")]),
            new IrBasicBlock("merge", [new IrCall("f7", "PPC_PsAdd", [F(5), F(5)]), new IrReturn(null)])
        ]);

        Assert.Equal(1, code.Split("fpr_ps1_5 = PpcNarrowPairedOperandInline(").Length - 1);
        Assert.Contains(Repacked(5), code);
    }

    [Fact]
    public void AnArgumentLeftAloneOnOnePathKeepsItsPackedValueInAMove()
    {
        var code = EmitBlocks([
            new IrBasicBlock("entry", [new IrBranch("beq", "pair", "merge")]),
            new IrBasicBlock("pair", [Pair(5), new IrJump("merge")]),
            new IrBasicBlock("merge", [ReadPair(5), new IrReturn(null)])
        ]);

        Assert.DoesNotContain(Repacked(5), code);
    }

    [Theory]
    [InlineData("PPC_PsqSt", 0, "PpcPsqStoreSource{f5.d, fpr_ps1_5}")]
    [InlineData("PPC_PsqSt", 1, "PpcPsqStoreSource{f5.d}")]
    [InlineData("PPC_PsqStKnown_00000000", 0, "PpcPsqStoreSource{f5.d, fpr_ps1_5}")]
    [InlineData("PPC_PsqStKnown_00000004", 0, "PpcPsqStoreSource{f5.d, fpr_ps1_5}")]
    public void QuantizedStoreKeepsDoubleAndOnlyTheRequestedLanesAfterPartialOverwrite(
        string target, int w, string source)
    {
        var code = Emit(Pair(5), new IrLoad("f5", new IrAddress("r3", 0), 8),
            new IrCall("", target, [IrValue.Register("r4"), F(5), IrValue.Imm(w), IrValue.Imm(0)]));
        Assert.Contains(source, code);
        Assert.DoesNotContain("PPC_PsqStKnownScalarInline", code);
    }

    [Theory]
    [InlineData("r4", "PPC_PsqStKnownScalarInline", "PPC_PsqStGqrInline")]
    [InlineData("r1", "PPC_PsqStKnownStackScalarInline", "PPC_PsqStStackInline")]
    public void GuardedSingleLaneStoreKeepsDoubleAndLeavesPs1Available(string register, string known, string fallback)
    {
        var code = Emit(Pair(5), new IrLoad("f5", new IrAddress("r3", 0), 8),
            new IrBinary("slot", IrValue.Register(register), IrValue.Imm(16), "add"),
            new IrCall("", "PPC_PsqStKnownGuarded_00000004",
                [IrValue.Register("slot"), F(5), IrValue.Imm(1), IrValue.Imm(3)]),
            ReadPair(5), ReadMovedPs1());
        Assert.Contains($"{known}<1u, 3u, 0x00000004u>", code);
        Assert.Contains($"else {fallback}<1u, 3u>", code);
        Assert.Contains("PpcPsqStoreSource{f5.d}", code);
        Assert.Contains(MovedPs1(5), code);
        Assert.DoesNotContain("PPC_PsFromScalarInline(f5.d)", code);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void DirectCallNeedsProofThatItCannotClobberAVolatileLane(bool overridable)
    {
        const uint address = 0x80002000u;
        var callee = new IrFunction("callee", "entry", [new IrBasicBlock("entry", [new IrReturn(null)])]);
        var contracts = new Dictionary<uint, GuestAbiContract> { [address] = GuestAbiContractAnalyzer.Analyze(callee) };
        var function = new IrFunction("caller", "entry", [new IrBasicBlock("entry", [
            Pair(5), new IrLoad("f5", new IrAddress("r3", 0), 8),
            new IrCall("", "func_80002000", []), ReadPair(5), ReadMovedPs1(), new IrReturn(null)
        ])]);
        var code = new CxxLinearCodeGenerator().Emit(0x80001000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment(),
            guestAbiContracts: contracts, modOverridableCallTargets: overridable ? new HashSet<uint> { address } : null);
        Assert.Equal(!overridable, code.Contains(MovedPs1(5)));
    }

    [Fact]
    public void ResolvedStoresUseTheRequiredLanes()
    {
        var address = new IrAddress("r3", 0);
        var code = Emit(new IrResolveGuestMemoryRange("range", IrValue.Register("r3"), 0, 24, true, true),
            new IrResolvedPsqLoad("f5", "range", IrValue.Register("r3"), 0, 0, 0, 0),
            new IrResolvedStore("range", address, 0, F(5), 8),
            new IrResolvedLoad("f5", "range", address, 0, 8),
            new IrResolvedPsqStore("range", IrValue.Register("r3"), 0, F(5), 0, 0, 0));

        Assert.Contains("WriteResolvedFloat64(range, 0u, r3, PPC_PsToScalarInline(f5.d))", code);
        Assert.Contains("PpcPsqStoreSource{f5.d, fpr_ps1_5}", code);
    }
}
