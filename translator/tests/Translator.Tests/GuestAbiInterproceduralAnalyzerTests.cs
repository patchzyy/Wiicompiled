using Translator.Core.Analysis;
using Translator.Core.Ir;
using Xunit;

namespace Translator.Tests;

public sealed class GuestAbiInterproceduralAnalyzerTests
{
    [Theory]
    [InlineData(true, true)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(false, false)]
    public void NativeWinnerStaysVisibleAcrossEveryRound(bool pure, bool typed)
    {
        var functions = new Dictionary<uint, IrFunction>
        {
            [0x80001000] = Function("caller", new IrCall("lr", "0x80002000", []), new IrReturn(IrValue.Register("r4"))),
            [0x80002000] = Function("wrapper", new IrCall("lr", "0x80003000", []), new IrReturn(null)),
            [0x80003000] = Function("replaced", new IrCall("lr", "0x80004000", []), new IrReturn(null)),
            [0x80004000] = Function("descendant", new IrAssign("r4", IrValue.Register("r9")), new IrReturn(null))
        };
        var replacement = GuestAbiContractAnalyzer.Analyze(Function("native", new IrReturn(IrValue.Register("r3"))))
            with { IsCallbackFreeLeaf = pure, HasNativeGprSignature = typed };
        var result = GuestAbiInterproceduralAnalyzer.Analyze(functions,
            new Dictionary<uint, GuestAbiContract> { [0x80003000] = replacement });
        Assert.Equal(1u << 9, result.Contracts[0x80003000].GprReadBeforeWriteMask);
        Assert.Equal(1u << 4, result.Contracts[0x80003000].GprDefiniteWriteMask);
        Assert.Equal(1u << 3, result.Contracts[0x80002000].GprReadBeforeWriteMask);
        Assert.Equal((1u << 3) | (1u << 4), result.Contracts[0x80001000].GprReadBeforeWriteMask);
        foreach (var address in new uint[] { 0x80001000, 0x80002000 })
        {
            Assert.Equal(0u, result.Contracts[address].GprPossibleWriteMask);
            Assert.Equal(0u, result.Contracts[address].GprDefiniteWriteMask);
        }
    }

    [Fact]
    public void OpaqueNativeWinnerFencesCallersAndKeepsOverrideEdges()
    {
        var functions = new Dictionary<uint, IrFunction>
        {
            [0x80001000] = Function("caller", new IrCall("lr", "0x80002000", []), new IrReturn(null)),
            [0x80002000] = Function("wrapper", new IrCall("lr", "0x80003000", []), new IrReturn(null)),
            [0x80003000] = Function("replaced", new IrReturn(null))
        };
        var native = GuestAbiContractAnalyzer.Analyze(Function("native",
            new IrIndirectCall("lr", IrValue.Register("ctr"), []), new IrReturn(null)));
        var contracts = GuestAbiInterproceduralAnalyzer.Analyze(functions,
            new Dictionary<uint, GuestAbiContract> { [0x80003000] = native }).Contracts;

        Assert.False(contracts[0x80003000].HasFullSynchronizationFence);
        Assert.True(contracts[0x80002000].HasFullSynchronizationFence);
        Assert.True(contracts[0x80001000].HasFullSynchronizationFence);
        var patched = GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(contracts, new HashSet<uint> { 0x80003000 });
        Assert.True(patched.SetEquals(functions.Keys));
    }

    [Fact]
    public void CallerDefinitionSuppressesCalleeReadAtFunctionEntry()
    {
        const uint caller = 0x80001000u;
        const uint callee = 0x80002000u;
        var functions = new Dictionary<uint, IrFunction>
        {
            [caller] = Function("caller",
                new IrAssign("r3", IrValue.Imm(7)),
                new IrCall("lr", "0x80002000", Array.Empty<IrValue>()),
                new IrReturn(null)),
            [callee] = Function("callee",
                new IrAssign("r4", IrValue.Register("r3")),
                new IrReturn(null))
        };

        var result = GuestAbiInterproceduralAnalyzer.Analyze(functions);

        Assert.Equal(0u, result.Contracts[caller].GprReadBeforeWriteMask & (1u << 3));
        Assert.NotEqual(0u, result.Contracts[caller].GprPossibleWriteMask & ((1u << 3) | (1u << 4)));
        Assert.Equal(1u << 3, result.Contracts[callee].GprReadBeforeWriteMask);
    }

    [Fact]
    public void KnownDirectCallIgnoresSyntacticAbiArgumentsNotReadByCallee()
    {
        const uint caller = 0x80001000u;
        const uint callee = 0x80002000u;
        var functions = new Dictionary<uint, IrFunction>
        {
            [caller] = Function("caller",
                new IrCall("lr", "0x80002000", new[]
                {
                    IrValue.Register("r3"),
                    IrValue.Register("r10"),
                    IrValue.Register("f1"),
                    IrValue.Register("f13")
                }),
                new IrReturn(null)),
            [callee] = Function("callee",
                new IrAssign("r4", IrValue.Register("r3")),
                new IrReturn(null))
        };

        var result = GuestAbiInterproceduralAnalyzer.Analyze(functions);
        var callerContract = result.Contracts[caller];

        Assert.Equal(1u << 3, callerContract.GprReadBeforeWriteMask);
        Assert.Equal(0u, callerContract.FprReadBeforeWriteMask);
    }

    [Fact]
    public void RecursiveFunctionsFormOneComponentAndReachFixedPoint()
    {
        const uint first = 0x80001000u;
        const uint second = 0x80002000u;
        var functions = new Dictionary<uint, IrFunction>
        {
            [first] = Function("first",
                new IrAssign("r5", IrValue.Register("r3")),
                new IrCall("lr", "0x80002000", Array.Empty<IrValue>()),
                new IrReturn(null)),
            [second] = Function("second",
                new IrAssign("r6", IrValue.Register("r4")),
                new IrCall("lr", "0x80001000", Array.Empty<IrValue>()),
                new IrReturn(null))
        };

        var result = GuestAbiInterproceduralAnalyzer.Analyze(functions);

        Assert.Contains(result.StronglyConnectedComponents,
            component => component.SequenceEqual(new[] { first, second }));
        Assert.Equal((1u << 3) | (1u << 4),
            result.Contracts[first].GprReadBeforeWriteMask & ((1u << 3) | (1u << 4)));
        Assert.Equal((1u << 3) | (1u << 4),
            result.Contracts[second].GprReadBeforeWriteMask & ((1u << 3) | (1u << 4)));
    }

    [Fact]
    public void PatchedFunctionReachesEveryTransitiveCallerButNotItsCallees()
    {
        // a calls b, b calls the patched c, c calls d, and e is unrelated.
        const uint a = 0x80001000u;
        const uint b = 0x80002000u;
        const uint c = 0x80003000u;
        const uint d = 0x80004000u;
        const uint e = 0x80005000u;
        var functions = new Dictionary<uint, IrFunction>
        {
            [a] = Function("a", new IrCall("lr", "0x80002000", Array.Empty<IrValue>()), new IrReturn(null)),
            [b] = Function("b", new IrCall("lr", "0x80003000", Array.Empty<IrValue>()), new IrReturn(null)),
            [c] = Function("c", new IrCall("lr", "0x80004000", Array.Empty<IrValue>()), new IrReturn(null)),
            [d] = Function("d", new IrReturn(null)),
            [e] = Function("e", new IrReturn(null))
        };
        var contracts = GuestAbiInterproceduralAnalyzer.Analyze(functions).Contracts;

        var reached = GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(contracts, new HashSet<uint> { c });

        Assert.Equal(new[] { a, b, c }, reached.OrderBy(static address => address));
        Assert.Empty(GuestAbiInterproceduralAnalyzer.WithTransitiveCallers(contracts, new HashSet<uint>()));
    }

    [Fact]
    public void DeepCallGraphDoesNotConsumeTheNativeStack()
    {
        const int count = 20_000;
        const uint start = 0x80000000u;
        var functions = new Dictionary<uint, IrFunction>(count);
        for (var index = 0; index < count; ++index)
        {
            var address = start + (uint)(index * 4);
            functions[address] = index + 1 == count
                ? Function($"f{index}", new IrReturn(null))
                : Function($"f{index}",
                    new IrCall("lr", $"0x{address + 4:X8}", Array.Empty<IrValue>()),
                    new IrReturn(null));
        }

        var result = GuestAbiInterproceduralAnalyzer.Analyze(functions);

        Assert.Equal(count, result.StronglyConnectedComponents.Count);
        Assert.All(result.StronglyConnectedComponents, static component => Assert.Single(component));
    }

    private static IrFunction Function(string name, params IrInstruction[] instructions) =>
        new(name, "entry", new[] { new IrBasicBlock("entry", instructions) });
}
