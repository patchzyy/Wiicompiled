using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// IR-level leaf inlining (performance audit T-INLINE). The splice happens before SSA, so every
/// negative case is a silent-corruption bug if it starts firing; hence more rejection tests than positive ones.
/// </summary>
public class LeafInliningTests
{
    private const uint Caller = MemoryLayout.RamBase;
    private const uint Callee = MemoryLayout.RamBase + 0x100;
    private const uint Callee2 = MemoryLayout.RamBase + 0x180;
    private const int ImageSize = 0x400;

    // --- minimal PowerPC encoder -------------------------------------------

    private static uint Blr() => 0x4E800020u;
    private static uint Bl(uint from, uint to) => 0x48000001u | ((to - from) & 0x03FFFFFCu);
    private static uint B(uint from, uint to) => 0x48000000u | ((to - from) & 0x03FFFFFCu);
    private static uint Bne(uint from, uint to) => 0x40820000u | ((to - from) & 0xFFFCu);
    private static uint Addi(int d, int a, int simm) =>
        0x38000000u | ((uint)d << 21) | ((uint)a << 16) | (uint)(simm & 0xFFFF);
    private static uint Lwz(int d, int a, int offset) =>
        0x80000000u | ((uint)d << 21) | ((uint)a << 16) | (uint)(offset & 0xFFFF);
    private static uint Stwu(int s, int a, int offset) =>
        0x94000000u | ((uint)s << 21) | ((uint)a << 16) | (uint)(offset & 0xFFFF);
    private static uint Cmpwi(int crf, int a, int simm) =>
        0x2C000000u | ((uint)crf << 23) | ((uint)a << 16) | (uint)(simm & 0xFFFF);
    private static uint Mflr(int d) => 0x7C0802A6u | ((uint)d << 21);
    private static uint Bctrl() => 0x4E800421u;
    private static uint Bctr() => 0x4E800420u;

    private static ProgramImage BuildImage(params (uint Address, uint Word)[] words)
    {
        var memory = new byte[ImageSize];
        foreach (var (address, word) in words)
        {
            BinaryPrimitives.WriteUInt32BigEndian(
                memory.AsSpan((int)(address - MemoryLayout.RamBase), 4), word);
        }

        return new ProgramImage(
            memory,
            AddressRange.FromStartAndSize(MemoryLayout.RamBase, ImageSize),
            AddressRange.FromStartAndSize(MemoryLayout.RamBase, ImageSize),
            default,
            "leaf-inlining");
    }

    private static TranslationOptions Options(
        bool inlining = true,
        IReadOnlySet<uint>? blocked = null,
        int maxCalleeInstructions = 32,
        int maxGrowthPercent = 50) =>
        TranslationOptions.Default with
        {
            KnownFunctionEntryPoints = new HashSet<uint> { Caller, Callee, Callee2 },
            EnableLeafInlining = inlining,
            LeafInliningBlockedTargets = blocked,
            LeafInliningMaxCalleeInstructions = maxCalleeInstructions,
            LeafInliningMaxCallerGrowthPercent = maxGrowthPercent,
            LeafInliningAllowMultiBlockCallees = true
        };

    private static FunctionTranslationResult Translate(
        ProgramImage image, uint entryPoint, TranslationOptions options) =>
        new FunctionTranslator(image).Translate(entryPoint, options);

    /// <summary>Caller that calls the leaf once and returns.</summary>
    private static (uint Address, uint Word)[] SimpleCaller(uint callee = Callee) =>
    [
        (Caller + 0, Addi(3, 3, 4)),
        (Caller + 4, Bl(Caller + 4, callee)),
        (Caller + 8, Addi(3, 3, 1)),
        (Caller + 12, Blr())
    ];

    // --- positive cases -----------------------------------------------------

    [Fact]
    public void CalleeWritesLandInTheCallerAndTheCallDisappears()
    {
        var image = BuildImage(
            [
                .. SimpleCaller(),
                (Callee + 0, Lwz(3, 3, 8)),
                (Callee + 4, Blr())
            ]);

        var inlined = Translate(image, Caller, Options());
        var reference = Translate(image, Caller, Options(inlining: false));

        Assert.Equal(1, inlined.Metrics.InlinedCallSites);
        Assert.Equal(2, inlined.Metrics.InlinedGuestInstructions);
        Assert.Equal(0, reference.Metrics.InlinedCallSites);
        Assert.Contains("InvokeDirectCpu<0x80000100u>(ctx);", reference.CxxCode, StringComparison.Ordinal);
        Assert.DoesNotContain("InvokeDirectCpu<0x80000100u>(ctx);", inlined.CxxCode);
        // The callee's load is now a load of the caller's own r3.
        Assert.Contains("MemoryInline::FlatRead32", inlined.CxxCode, StringComparison.Ordinal);
        Assert.Contains("inline leaf 0x80000100", inlined.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void CompareInsideTheSpliceIsFusedIntoTheFollowingBranch()
    {
        // Both successors immediately overwrite CR0, which is what makes the
        // spliced compare's only consumer the caller's branch.
        var image = BuildImage(
            [
                (Caller + 0, Bl(Caller + 0, Callee)),
                (Caller + 4, Bne(Caller + 4, Caller + 16)),
                (Caller + 8, Cmpwi(0, 3, 0)),
                (Caller + 12, Blr()),
                (Caller + 16, Cmpwi(0, 5, 0)),
                (Caller + 20, Blr()),
                (Callee + 0, Cmpwi(0, 4, 7)),
                (Callee + 4, Blr())
            ]);

        var code = Translate(image, Caller, Options()).CxxCode;

        Assert.Contains(
            "if ((static_cast<int32_t>(r4) != static_cast<int32_t>(7)))",
            code, StringComparison.Ordinal);
    }

    [Fact]
    public void EveryCallSiteOfTheSameCalleeIsSplicedIndependently()
    {
        var image = BuildImage(
            [
                (Caller + 0, Bl(Caller + 0, Callee)),
                (Caller + 4, Bl(Caller + 4, Callee)),
                (Caller + 8, Blr()),
                (Callee + 0, Lwz(3, 3, 8)),
                (Callee + 4, Blr())
            ]);

        var result = Translate(image, Caller, Options());

        Assert.Equal(2, result.Metrics.InlinedCallSites);
        Assert.Equal(2, CountOccurrences(result.CxxCode, "inline leaf 0x80000100"));
        Assert.DoesNotContain("InvokeDirectCpu<0x80000100u>(ctx);", result.CxxCode);
    }

    [Fact]
    public void TailCallToALeafIsSplicedAheadOfTheCallersReturn()
    {
        var image = BuildImage(
            [
                (Caller + 0, Addi(3, 3, 4)),
                (Caller + 4, B(Caller + 4, Callee)),
                (Callee + 0, Lwz(3, 3, 8)),
                (Callee + 4, Blr())
            ]);

        var result = Translate(image, Caller, Options());

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        Assert.DoesNotContain("InvokeDirectCpu<0x80000100u>(ctx);", result.CxxCode);
    }

    // --- acyclic multi-block callees ----------------------------------------

    /// <summary>Compare, branch, one arm, join - the shape of nw4r list walkers.</summary>
    private static (uint Address, uint Word)[] DiamondCallee() =>
    [
        (Callee + 0, Cmpwi(0, 3, 0)),
        (Callee + 4, Bne(Callee + 4, Callee + 12)),
        (Callee + 8, Addi(3, 3, 1)),
        (Callee + 12, Blr())
    ];

    [Fact]
    public void AnAcyclicMultiBlockCalleeIsSplicedWithItsOwnControlFlow()
    {
        var image = BuildImage([.. SimpleCaller(), .. DiamondCallee()]);

        var result = Translate(image, Caller, Options());

        Assert.Equal(1, result.Metrics.InlinedCallSites);
        Assert.Equal(4, result.Metrics.InlinedGuestInstructions);
        Assert.DoesNotContain("InvokeDirectCpu<0x80000100u>(ctx);", result.CxxCode);
        // The callee's blocks are now blocks of the caller, under call-site
        // local labels, and the branch skips the arm exactly as it did inside
        // the callee.
        Assert.Contains("loc_inl0_0x80000100:", result.CxxCode, StringComparison.Ordinal);
        Assert.Contains("loc_inl0_0x80000108:", result.CxxCode, StringComparison.Ordinal);
        Assert.Contains("loc_inl0_0x8000010C:", result.CxxCode, StringComparison.Ordinal);
        Assert.Contains("goto loc_inl0_0x8000010C;", result.CxxCode, StringComparison.Ordinal);
        // The callee's return became the caller's continuation, which is where
        // the code after the call site now lives.
        Assert.Contains("loc_inl0_cont_80000100:", result.CxxCode, StringComparison.Ordinal);
        Assert.Equal(
            new IrJump("inl0_cont_80000100"),
            Block(result, "inl0_0x8000010C").Instructions[^1]);
        result.Ssa.ValidateUseDef();
    }

    [Fact]
    public void EachMultiBlockCallSiteGetsItsOwnCopyOfTheCalleesLabels()
    {
        var image = BuildImage(
            [
                (Caller + 0, Bl(Caller + 0, Callee)),
                (Caller + 4, Bl(Caller + 4, Callee)),
                (Caller + 8, Blr()),
                .. DiamondCallee()
            ]);

        var result = Translate(image, Caller, Options(maxGrowthPercent: 100_000));

        Assert.Equal(2, result.Metrics.InlinedCallSites);
        Assert.Contains("loc_inl0_cont_80000100:", result.CxxCode, StringComparison.Ordinal);
        Assert.Contains("loc_inl1_cont_80000100:", result.CxxCode, StringComparison.Ordinal);
        result.Ssa.ValidateUseDef();
    }

    [Fact]
    public void SplicedLabelsCanNeverBeReadBackAsAGuestAddress()
    {
        // A `loc_XXXXXXXX` label is how the emitter reports an interior resume
        // point of the caller. A spliced copy of the callee is not one, so its
        // labels must not parse as an address.
        var image = BuildImage([.. SimpleCaller(), .. DiamondCallee()]);

        var result = Translate(image, Caller, Options());

        var spliced = result.LinearIr.Blocks
            .Select(block => block.Label)
            .Where(label => label.StartsWith("inl", StringComparison.Ordinal))
            .ToArray();
        Assert.NotEmpty(spliced);
        foreach (var label in spliced)
        {
            Assert.False(
                uint.TryParse(label, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out _),
                $"Spliced label '{label}' is readable as a guest address.");
        }
    }

    // --- rejection cases ----------------------------------------------------

    public static TheoryData<string, uint[]> RejectedCallees() => new()
    {
        { "loop", [Addi(4, 4, -1), Cmpwi(0, 4, 0), Bne(8, 0), Blr()] },
        { "reads lr", [Mflr(0), Blr()] },
        { "reads lr on one arm", [Cmpwi(0, 3, 0), Bne(4, 12), Mflr(0), Blr()] },
        { "call", [Bl(Callee, Callee2), Blr()] },
        { "call on one arm", [Cmpwi(0, 3, 0), Bne(4, 12), Bl(Callee + 8, Callee2), Blr()] },
        { "indirect call", [Bctrl(), Blr()] },
        { "indirect branch", [Bctr()] },
        // a second r1 epoch breaks the stack aliasing model used after inlining
        { "stack frame", [Stwu(1, 1, -16), Addi(3, 3, 1), Addi(1, 1, 16), Blr()] }
    };

    [Theory]
    [MemberData(nameof(RejectedCallees))]
    public void ACalleeThatIsNotAPlainLeafIsRejected(string shape, uint[] callee)
    {
        var image = BuildImage(
            [
                .. SimpleCaller(),
                .. callee.Select((word, index) => (Callee + (uint)index * 4, word)),
                (Callee2 + 0, Addi(3, 3, 1)),
                (Callee2 + 4, Blr())
            ]);

        var result = Translate(image, Caller, Options());

        Assert.True(result.Metrics.InlinedCallSites == 0, shape);
        Assert.Contains("InvokeDirectCpu<0x80000100u>(ctx);", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void AnOversizedCalleeIsRejected()
    {
        var body = new List<(uint, uint)>(SimpleCaller());
        for (var index = 0; index < 8; index++)
        {
            body.Add((Callee + (uint)(index * 4), Addi(3, 3, 1)));
        }
        body.Add((Callee + 32, Blr()));

        var image = BuildImage([.. body]);

        Assert.Equal(1, Translate(image, Caller, Options(maxCalleeInstructions: 16)).Metrics.InlinedCallSites);
        Assert.Equal(0, Translate(image, Caller, Options(maxCalleeInstructions: 4)).Metrics.InlinedCallSites);
    }

    [Fact]
    public void ABlockedAddressAnywhereInsideTheCalleeIsRejected()
    {
        // A native registration or mod patch inside the decoded body means the
        // runtime winner is not these bytes.
        var image = BuildImage(
            [
                .. SimpleCaller(),
                (Callee + 0, Lwz(3, 3, 8)),
                (Callee + 4, Addi(3, 3, 1)),
                (Callee + 8, Blr())
            ]);

        Assert.Equal(
            0,
            Translate(image, Caller, Options(blocked: new HashSet<uint> { Callee })).Metrics.InlinedCallSites);
        Assert.Equal(
            0,
            Translate(image, Caller, Options(blocked: new HashSet<uint> { Callee + 4 })).Metrics.InlinedCallSites);
        Assert.Equal(1, Translate(image, Caller, Options()).Metrics.InlinedCallSites);
    }

    [Fact]
    public void GrowthBudgetStopsInliningOnceTheCallerWouldBalloon()
    {
        var words = new List<(uint, uint)>
        {
            (Caller + 0, Bl(Caller + 0, Callee)),
            (Caller + 4, Bl(Caller + 4, Callee)),
            (Caller + 8, Bl(Caller + 8, Callee)),
            (Caller + 12, Blr())
        };
        for (var index = 0; index < 12; index++)
        {
            words.Add((Callee + (uint)(index * 4), Addi(3, 3, 1)));
        }
        words.Add((Callee + 48, Blr()));

        var image = BuildImage([.. words]);

        var generous = Translate(image, Caller, Options(maxGrowthPercent: 100_000)).Metrics.InlinedCallSites;
        var stingy = Translate(image, Caller, Options(maxGrowthPercent: 0)).Metrics.InlinedCallSites;

        Assert.Equal(3, generous);
        Assert.InRange(stingy, 0, 2);
    }

    [Theory]
    [InlineData(true, false)]
    [InlineData(true, true)]
    [InlineData(false, false)]
    public void TightBudgetPrefersAnEligibleLoopCall(bool repeats, bool blocked)
    {
        var words = new List<(uint, uint)>
        {
            (Caller, Bl(Caller, Callee)),
            (Caller + 4, Addi(7, 7, -1)),
            (Caller + 8, Bl(Caller + 8, Callee2)),
            (Caller + 12, Cmpwi(0, 7, 0)),
            (Caller + 16, Bne(Caller + 16, repeats ? Caller + 4 : Caller + 24)),
            (Caller + 20, Addi(3, 3, 1)),
            (Caller + 24, Blr())
        };
        // Each leaf fits in the minimum budget, but both together exceed it.
        foreach (var target in new[] { Callee, Callee2 })
        {
            for (var index = 0u; index < 14; ++index)
                words.Add((target + 4 * index, Addi(3, 3, 1)));
            words.Add((target + 56, Blr()));
        }

        var image = BuildImage([.. words]);
        var options = Options(maxGrowthPercent: 0, blocked: blocked ? new HashSet<uint> { Callee2 + 4 } : null);
        var result = Translate(image, Caller, options);
        Assert.Equal(1, result.Metrics.InlinedCallSites);
        var retained = repeats && !blocked ? Callee : Callee2;
        Assert.Contains($"InvokeDirectCpu<0x{retained:X8}u>(ctx);", result.CxxCode, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ResumableCallersAndModulesAreNeverInlinedInto(bool module)
    {
        // Continuation call sites place labels keyed by guest instruction address
        // inside the emitted body; a duplicated guest instruction stream cannot
        // coexist with that.
        var image = BuildImage(
            [
                .. SimpleCaller(),
                (Callee + 0, Lwz(3, 3, 8)),
                (Callee + 4, Blr())
            ]);

        var options = module
            ? Options() with
            {
                ModuleLinkBase = 0x80800000u,
                ModuleGuestBase = 0x80900000u,
                ModuleLinkedCodeSize = 0x1000
            }
            : Options() with { LrContinuationCallTargets = new HashSet<uint> { Callee2 } };

        Assert.Equal(0, Translate(image, Caller, options).Metrics.InlinedCallSites);
    }

    [Fact]
    public void ASelfRecursiveCallIsNeverInlined()
    {
        var image = BuildImage(
            [
                (Caller + 0, Bl(Caller + 0, Caller)),
                (Caller + 4, Blr())
            ]);

        Assert.Equal(0, Translate(image, Caller, Options()).Metrics.InlinedCallSites);
    }

    // --- classifier unit tests ---------------------------------------------

    [Fact]
    public void ACalleeWithAnOpaqueHelperOrWithoutAReturnIsRefused()
    {
        (IrFunction Callee, LeafInlineRejection Reason)[] cases =
        [
            (Single(new IrCall(string.Empty, "OSSystemCall", []), new IrReturn(null)), LeafInlineRejection.OpaqueHelper),
            (Single(new IrAssign("r3", IrValue.Imm(1))), LeafInlineRejection.NoTerminatingReturn)
        ];
        foreach (var (callee, reason) in cases)
        {
            LeafFunctionInliner.TryCreateCandidate(Callee, callee, [], new LeafInliningPolicy(), out var rejection);
            Assert.Equal(reason, rejection);
        }
    }

    [Fact]
    public void FallthroughBranchSharesTheCompareBlockOnlyWhenItHasNoOtherPredecessor()
    {
        var policy = new LeafInliningPolicy(MaxCalleeAcyclicBlocks: 3);
        var split = new IrFunction("split", "compare",
        [
            new IrBasicBlock("compare",
            [
                new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false),
                new IrTracePpc(Callee, "cmpwi r3,0", "0x2C030000")
            ]),
            new IrBasicBlock("branch",
            [
                new IrTracePpc(Callee + 4, "bne taken", "0x40820008"),
                new IrBranch("bne", "taken", "other")
            ]),
            new IrBasicBlock("other", [new IrTracePpc(Callee + 8, "blr", "0x4E800020"), new IrReturn(null)]),
            new IrBasicBlock("taken", [new IrTracePpc(Callee + 12, "blr", "0x4E800020"), new IrReturn(null)])
        ]);
        var candidate = LeafFunctionInliner.TryCreateCandidate(Callee, split, [], policy, out var rejection);
        Assert.Equal(LeafInlineRejection.None, rejection);
        Assert.NotNull(candidate);
        Assert.Equal(3, candidate.Blocks!.Count);
        Assert.IsType<IrBranch>(candidate.Blocks[0].Instructions[^1]);
        Assert.Equal(4, candidate.GuestInstructionCount);

        var shared = new IrFunction("shared", "entry",
        [
            new IrBasicBlock("entry",
            [
                new IrTracePpc(Callee - 4, "bne branch", "0x40820008"),
                new IrBranch("bne", "branch", "compare")
            ]),
            .. split.Blocks
        ]);
        Assert.Null(LeafFunctionInliner.TryCreateCandidate(
            Callee - 4, shared, [], policy with { MaxCalleeAcyclicBlocks = 4 }, out var sharedRejection));
        Assert.Equal(LeafInlineRejection.MultipleBlocks, sharedRejection);
    }

    private static IrFunction Single(params IrInstruction[] instructions) =>
        new("leaf", "entry", [new IrBasicBlock("entry", instructions)]);

    private static IrBasicBlock Block(FunctionTranslationResult result, string label) =>
        result.LinearIr.Blocks.Single(
            block => string.Equals(block.Label, label, StringComparison.Ordinal));

    private static int CountOccurrences(string haystack, string needle) =>
        haystack.Split(needle).Length - 1;
}
