using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

public sealed class GqrPropagationAccuracyTests
{
    private const uint Root = 0x80001000;
    private const uint Callee = 0x80002000;
    private const uint Sink = 0x80003000;
    private const uint Initial = 0x00070007;

    [Theory]
    [InlineData("indirect", 255)]
    [InlineData("guessed", 255)]
    [InlineData("bounded", 0)]
    public void TailDispatchAffectsCallersButNotListedCases(string kind, int expectedMask)
    {
        IrInstruction exit = kind == "indirect"
            ? new IrIndirectJump(IrValue.Register("ctr"))
            : new IrJumpTable("ctr", [new IrJumpTableCase(0x80002010, "case")], kind == "guessed");
        var callee = new IrFunction("callee", "entry",
        [
            new IrBasicBlock("entry", [exit]),
            new IrBasicBlock("case", [Load(5), new IrReturn(null)])
        ]);
        var caller = Body(new IrAssign("gqr5", IrValue.Imm(Initial)), Call(Callee), Load(5), Call(Sink));
        var result = Analyze(caller, callee);
        Assert.Equal(expectedMask, result.WriteMasks[Callee]);
        Assert.Equal(expectedMask | (1 << 5), result.WriteMasks[Root]);
        Assert.Equal(kind == "bounded", result.EntryConstants[Sink].ContainsKey("gqr5"));
        Assert.Equal(kind == "bounded" ? Initial : (uint?)null,
            KnownLoads(caller, result.WriteMasks).Single());

        if (kind != "indirect")
        {
            var specialized = GqrConstantPropagation.Specialize(callee, result.EntryConstants[Callee]);
            Assert.Equal(Initial, specialized.Blocks[1].Instructions.OfType<IrResolvedPsqLoad>().Single().KnownGqr);
        }
    }

    [Fact]
    public void McrxrClearsTheCarryBitBeforeMfxerFeedsGqr()
    {
        var function = new SsaTransformer().Convert(Body(
            new IrAssign("r3", IrValue.Imm(0x20000000)),
            new IrBinary("xer", IrValue.Register("r3"), IrValue.Imm(0xE000FF7F), "and"),
            new IrCall("cr", "PPC_Mcrxr", [IrValue.Imm(0)]),
            new IrBinary("r4", IrValue.Register("xer"), IrValue.Imm(0xE000FF7F), "and"),
            new IrBinary("r4", IrValue.Register("r4"), IrValue.Imm(11), "shr"),
            new IrAssign("gqr5", IrValue.Register("r4")),
            new IrCall("f1", "PPC_PsqL", [IrValue.Register("r5"), IrValue.Imm(0), IrValue.Imm(5)]),
            Call(Sink))).Function;

        Assert.Contains(GqrConstantPropagation.Specialize(function).Blocks[0].Instructions,
            instruction => instruction is IrCall { Target: "PPC_PsqL" });
        Assert.False(Analyze(function).EntryConstants[Sink].ContainsKey("gqr5"));
    }

    [Theory]
    [InlineData(917, 32, false, true)]
    [InlineData(918, 64, true, false)]
    [InlineData(9, 0, true, true)]
    [InlineData(null, 255, false, false)]
    public void SprWriteInvalidatesOnlyPossibleGqrs(int? spr, int mask, bool keep5, bool keep6)
    {
        var target = spr.HasValue ? IrValue.Imm(spr.Value) : IrValue.Register("r4");
        var writer = Body(new IrCall("", "PPC_WriteSpr", [target, IrValue.Register("r3")]),
            Load(5), Load(6), Call(Sink));
        var caller = Body(new IrAssign("gqr5", IrValue.Imm(Initial)),
            new IrAssign("gqr6", IrValue.Imm(Initial)), Call(Callee), Load(5), Load(6));
        var result = Analyze(caller, writer);
        Assert.Equal(mask, result.WriteMasks[Callee]);
        Assert.Equal(keep5, result.EntryConstants[Sink].ContainsKey("gqr5"));
        Assert.Equal(keep6, result.EntryConstants[Sink].ContainsKey("gqr6"));
        uint?[] expected = [keep5 ? Initial : null, keep6 ? Initial : null];
        Assert.Equal(expected, KnownLoads(caller, result.WriteMasks));
        Assert.Equal(expected, KnownLoads(writer, result.WriteMasks, result.EntryConstants[Callee]));
    }

    [Theory]
    [InlineData(1, "xer")]
    [InlineData(8, "lr")]
    [InlineData(9, "ctr")]
    [InlineData(26, "srr0")]
    [InlineData(27, "srr1")]
    [InlineData(920, "hid2")]
    [InlineData(1008, "hid0")]
    [InlineData(1009, "hid1")]
    [InlineData(null, "srr0")]
    public void SprWriteReplacesTheSourceOfALaterGqrWrite(int? spr, string register)
    {
        var target = spr.HasValue ? IrValue.Imm(spr.Value) : IrValue.Register("r6");
        var function = Body(new IrAssign(register, IrValue.Imm(Initial)),
            new IrCall("", "PPC_WriteSpr", [target, IrValue.Register("r3")]),
            new IrAssign("r4", IrValue.Register(register)), new IrAssign("gqr5", IrValue.Register("r4")),
            Load(5), Call(Sink));
        var result = Analyze(function);
        Assert.Null(Assert.Single(KnownLoads(function, result.WriteMasks)));
        Assert.False(result.EntryConstants[Sink].ContainsKey("gqr5"));
    }

    [Fact]
    public void SprWriteToGqrZeroReceivesTheSameCheckAsAnAssignment()
    {
        var write = new IrCall("", "PPC_WriteSpr", [IrValue.Imm(912), IrValue.Register("r4")]);
        var function = Body(write);
        Assert.Equal(GqrInvariantWriteKind.Unproven, GqrFunctionSummary.Create(function).Gqr0Writes);
        var enforced = GqrConstantPropagation.EnforceInvariants(function, new Dictionary<string, uint> { ["gqr0"] = 0 });
        var check = Assert.IsType<IrCall>(enforced.Blocks[0].Instructions[0]);
        Assert.Equal(GqrConstantPropagation.InvariantCheckTarget, check.Target);
        Assert.Equal(write.Arguments[1], check.Arguments[2]);
        Assert.Same(write, enforced.Blocks[0].Instructions[1]);
    }

    [Fact]
    public void DynamicSprWriteChecksTheResultOfTheWrite()
    {
        var write = new IrCall("", "PPC_WriteSpr", [IrValue.Register("r3"), IrValue.Register("r4")]);
        var function = Body(write);
        Assert.Equal(GqrInvariantWriteKind.Unproven, GqrFunctionSummary.Create(function).Gqr0Writes);
        var enforced = GqrConstantPropagation.EnforceInvariants(function, new Dictionary<string, uint> { ["gqr0"] = 0 });
        Assert.Same(write, enforced.Blocks[0].Instructions[0]);
        var check = Assert.IsType<IrCall>(enforced.Blocks[0].Instructions[1]);
        Assert.Equal(GqrConstantPropagation.InvariantCheckTarget, check.Target);
        Assert.Equal(IrValue.Register("gqr0"), check.Arguments[2]);
    }

    [Theory]
    [InlineData("OSSystemCall", false)]
    [InlineData("PPC_GetCarry", true)]
    public void LoopBackedgeIncludesHiddenHelperEffects(string helper, bool preserved)
    {
        var function = new IrFunction("loop", "entry",
        [
            new IrBasicBlock("entry", [new IrAssign("gqr5", IrValue.Imm(Initial)), new IrJump("loop")]),
            new IrBasicBlock("loop", [Load(5), Call(Sink), new IrCall("", helper, []), new IrBranch("beq", "loop", "exit")]),
            new IrBasicBlock("exit", [new IrReturn(null)])
        ]);
        var result = Analyze(function);
        Assert.Equal(preserved, result.EntryConstants[Sink].ContainsKey("gqr5"));
        var specialized = GqrConstantPropagation.Specialize(function, calleeWriteMasks: result.WriteMasks);
        var load = Assert.IsType<IrResolvedPsqLoad>(specialized.Blocks[1].Instructions[0]);
        Assert.Equal(preserved ? Initial : (uint?)null, load.KnownGqr);
    }

    [Fact]
    public void ResolvedLoadsReplaceAllReachingDefinitions()
    {
        var address = new IrAddress("r8", 0);
        var function = Body(new IrAssign("r3", IrValue.Imm(Initial)), new IrAssign("r4", IrValue.Imm(Initial)),
            new IrAssign("r5", IrValue.Imm(Initial)), new IrResolvedLoad("r3", "range", address, 0, 4),
            new IrResolvedLoadPair("r4", "r5", "range", address with { Offset = 4 }, address with { Offset = 8 }, 4, 4),
            new IrAssign("gqr3", IrValue.Register("r3")), new IrAssign("gqr4", IrValue.Register("r4")),
            new IrAssign("gqr5", IrValue.Register("r5")), Load(3), Load(4), Load(5), Call(Sink));
        var result = Analyze(function);
        Assert.Empty(result.EntryConstants[Sink]);
        Assert.Equal(new uint?[] { null, null, null }, KnownLoads(function, result.WriteMasks));
    }

    private static IrFunction Body(params IrInstruction[] body) =>
        new("body", "entry", [new IrBasicBlock("entry", [.. body, new IrReturn(null)])]);

    private static IrResolvedPsqLoad Load(uint index) =>
        new("f1", "range", IrValue.Register("r8"), 0, 0, index, null);

    private static IrCall Call(uint target) => new("", $"0x{target:X8}", []);

    private static uint?[] KnownLoads(IrFunction function, IReadOnlyDictionary<uint, byte> masks,
        IReadOnlyDictionary<string, uint>? entry = null) =>
        GqrConstantPropagation.Specialize(function, entry, masks).Blocks[0].Instructions
            .OfType<IrResolvedPsqLoad>().Select(load => load.KnownGqr).ToArray();

    private static GqrInterproceduralResult Analyze(IrFunction caller, IrFunction? callee = null) =>
        GqrInterproceduralAnalysis.Analyze(new Dictionary<uint, GqrFunctionSummary>
        {
            [Root] = GqrFunctionSummary.Create(caller),
            [Callee] = GqrFunctionSummary.Create(callee ?? Body()),
            [Sink] = GqrFunctionSummary.Create(Body())
        }, [Root]);
}
