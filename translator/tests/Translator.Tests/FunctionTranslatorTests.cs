using System;
using System.Collections.Generic;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Analysis.Representation;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class FunctionTranslatorTests
{
    [Theory]
    [InlineData(0x8C040001u, 0x9C060001u, 0x34A5FFFFu, 0x4082FFF4u, 1)]
    [InlineData(0x8C04FFFFu, 0x9C06FFFFu, 0x34A5FFFFu, 0x4082FFF4u, -1)]
    [InlineData(0x8C040001u, 0x9C06FFFFu, 0x34A5FFFFu, 0x4082FFF4u, 0)]
    [InlineData(0x8C040001u, 0x9C260001u, 0x34A5FFFFu, 0x4082FFF4u, 0)]
    [InlineData(0x8C040001u, 0x9C060001u, 0x3484FFFFu, 0x4082FFF4u, 0)]
    [InlineData(0x8C040001u, 0x9C060001u, 0x34A5FFFEu, 0x4082FFF4u, 0)]
    [InlineData(0x8C040001u, 0x9C060001u, 0x34A5FFFFu, 0x4182FFF4u, 0)]
    public void TranslateRecognizesCountedByteCopies(uint load, uint store, uint decrement, uint branch, int step)
    {
        uint[] words = [0x4800000C, load, store, decrement, branch, 0x4E800020];
        var image = TranslatorCppTestHarness.CreateImage(
            words.Select((value, i) => (MemoryLayout.RamBase + (uint)i * 4, value)).ToArray());
        var code = new FunctionTranslator(image).Translate(MemoryLayout.RamBase, TranslationOptions.Default).CxxCode;

        if (step == 0) Assert.DoesNotContain("CopyByteLoopPrefix", code);
        else Assert.Contains($"CopyByteLoopPrefix<{step}>(r4, r6, r5)", code);
        Assert.Contains("FlatRead8(", code);
        Assert.Contains("FlatWrite8(", code);
    }

    [Theory]
    [InlineData(-1, 0u, true, true)]
    [InlineData(15, 0x7D8C3A15u, false, true)] // add. r12,r12,r7
    [InlineData(22, 0x4082FFD4u, false, true)] // bne past the first instruction of the loop
    [InlineData(39, 0x396B0002u, true, false)] // addi r11,r11,2
    [InlineData(52, 0x4082FF98u, true, false)]
    public void TranslateRecognizesSqrtLoops(int changed, uint word, bool high, bool low)
    {
        // __ieee754_sqrt from the last doubling before its loops to the end of the second one
        uint[] words =
        [
            0x54050FFE, 0x7C863214, 0x7CC52214, 0x7C000214, 0x39200000, 0x39600000, 0x39400000, 0x39800000,
            0x3CE00020, 0x48000030, 0x7C8B3A14, 0x7C043000, 0x41810010, 0x7D643A14, 0x7CC43050, 0x7D8C3A14,
            0x54050FFE, 0x7C863214, 0x7CC52214, 0x7C000214, 0x54E7F87E, 0x2C070000, 0x4082FFD0, 0x3CE08000,
            0x4800006C, 0x7C0B3000, 0x7D655B78, 0x7D093A14, 0x41800010, 0x40820044, 0x7C080040, 0x4181003C,
            0x55040000, 0x7D283A14, 0x3C848000, 0x28040000, 0x40820010, 0x55240001, 0x40820008, 0x396B0001,
            0x7C004040, 0x7CC53050, 0x40800008, 0x38C6FFFF, 0x7C080050, 0x7D4A3A14, 0x54050FFE, 0x7C863214,
            0x7CC52214, 0x7C000214, 0x54E7F87E, 0x2C070000, 0x4082FF94, 0x4E800020
        ];
        if (changed >= 0) words[changed] = word;
        var image = TranslatorCppTestHarness.CreateImage(
            words.Select((value, i) => (MemoryLayout.RamBase + (uint)i * 4, value)).ToArray());
        var code = new FunctionTranslator(image).Translate(MemoryLayout.RamBase, TranslationOptions.Default).CxxCode;

        AssertPrefix("PpcSqrtHighWordPrefix(r6, r0, r7, r11, r12);", 0x80000028u, high);
        AssertPrefix("PpcSqrtLowWordPrefix(r6, r0, r7, r11, r9, r10, r12);", 0x80000064u, low);

        void AssertPrefix(string call, uint loop, bool expected)
        {
            var name = call[..call.IndexOf('(')];
            Assert.Equal(expected ? 2 : 1, code.Split(name).Length);
            if (expected) Assert.Matches($@"loc_{loop:X8}:\s*\{{\s*{System.Text.RegularExpressions.Regex.Escape(call)}", code);
        }
    }

    [Fact]
    public void SeedsIncludeUnnamedCodeAndCallbacksButExcludeData()
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry, 0x4E800020), (entry + 0x10, 0x4E800020), (entry + 0x20, 0x4E800020),
            (entry + 0x24, 0x38600001), (entry + 0x28, 0x38600002), (entry + 0x30, 0x4E800020),
            (entry + 0x90, 0x4E800020));
        var map = FunctionMap.Parse(["80000010", "80000020 Named", "80000040 literal", "80000090 data"], "test");
        AddressRange[] text = [new(entry, entry + 0x60)];
        uint[] pointers = [entry + 0x28, entry + 0x30, entry + 0x30, entry + 0x31, entry + 0x40, entry + 0x90];
        Assert.Equal(new uint[] { entry, entry + 0x10, entry + 0x20, entry + 0x30 },
            FunctionSeeds.Collect(image, entry, map, text, pointers));
        Assert.Equal(new uint[] { entry, entry + 0x30 },
            FunctionSeeds.Collect(image, entry, null, text, pointers));
    }

    [Fact]
    public void SeedsIncludeConstantCtrCallsAndTailBranchesOnlyInExecutableCode()
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry, 0x3C608001), (entry + 4, 0x39838000), (entry + 8, 0x7D8903A6), (entry + 12, 0x4E800421),
            (entry + 16, 0x3D608000), (entry + 20, 0x616C8010), (entry + 24, 0x7D8903A6), (entry + 28, 0x4E800420),
            (entry + 32, 0x3C608001), (entry + 36, 0x39838020), (entry + 40, 0x7D6903A6), (entry + 44, 0x4E800421),
            (entry + 48, 0x3C608001), (entry + 52, 0x39838030), (entry + 56, 0x7D8903A6), (entry + 60, 0x4E800421),
            (entry + 64, 0x3C608001), (entry + 68, 0x39838040), (entry + 72, 0x7D8903A6), (entry + 76, 0x4E800421),
            (entry + 0x8000, 0x806DE7F8), (entry + 0x8004, 0x4E800020),
            (entry + 0x8010, 0x4E800020), (entry + 0x8020, 0x4E800020),
            (entry + 0x8030, 0x4E800020), (entry + 0x8040, 0x4E800020));
        AddressRange[] text = [new(entry, entry + 64), new(entry + 0x8000, entry + 0x8024), new(entry + 0x8040, entry + 0x8044)];
        Assert.Equal(new uint[] { entry, entry + 0x8000, entry + 0x8010 },
            FunctionSeeds.Collect(image, entry, null, text, []));
    }

    [Theory]
    [InlineData(0x38A0000E, 0x48000014, true)]
    [InlineData(0x3980000E, 0x48000014, false)]
    [InlineData(0x48000011, 0x48000014, false)]
    [InlineData(0x38A0000E, 0x48000015, false)]
    [InlineData(0x38A0000E, 0x48000100, false)]
    [InlineData(0x38A0000E, 0x4E800020, false)]
    public void SeedsFollowSelectedCallbacksToASharedCtrCall(uint between, uint branch, bool found)
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry, 0x3D808000), (entry + 4, between), (entry + 8, 0x398C0080), (entry + 12, branch),
            (entry + 16, 0x3D808000), (entry + 20, 0x38A00001), (entry + 24, 0x618C0090), (entry + 28, 0x60000000),
            (entry + 32, 0x8004007C), (entry + 36, 0x2C0C0000), (entry + 40, 0x4182000C),
            (entry + 44, 0x7D8903A6), (entry + 48, 0x4E800421), (entry + 52, 0x4E800020),
            (entry + 128, 0x4E800020), (entry + 144, 0x4E800020));
        var seeds = FunctionSeeds.Collect(image, entry, null, [new(entry, entry + 148)], []);
        Assert.Equal(found, seeds.Contains(entry + 128));
        Assert.Contains(entry + 144, seeds);
    }

    [Fact]
    public void DiscoveryAcceptsLargeStraightLineFunction()
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage(Enumerable.Range(0, 9001)
            .Select(i => (entry + (uint)i * 4, i == 9000 ? 0x4E800020u : 0x60000000u)).ToArray());
        var result = new FunctionTranslator(image).Discover(entry);
        Assert.Equal(9001, result.Instructions.Count);
    }

    [Theory]
    [InlineData(0x4E800021u)] // blrl
    [InlineData(0x4D820021u)] // beqlrl
    public void LinkedLrBranchAlignsTheSavedTargetBeforeDispatch(uint branch)
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage((entry, branch), (entry + 4, 0x4E800020));
        var result = new FunctionTranslator(image).Translate(entry);
        var call = Assert.Single(result.Ssa.Function.Blocks.SelectMany(b => b.Instructions).OfType<IrIndirectCall>());
        var target = call.Target.RegisterName;
        var code = result.CxxCode;
        var save = code.IndexOf($"{target} = ctx->lr;", StringComparison.Ordinal);
        Assert.True(save >= 0, code);
        var link = code.IndexOf("ctx->lr = 0x80000004u;", save, StringComparison.Ordinal);
        Assert.True(link > save, code);
        Assert.Contains($"InvokeIndirectCpu({target} & ~3u, ctx, &indirect_site);", code[link..]);
    }

    [Theory]
    [InlineData(0x4E800420u, false)] // bctr
    [InlineData(0x4E800421u, true)] // bctrl
    [InlineData(0x4D820420u, false)] // beqctr
    [InlineData(0x4D820421u, true)] // beqctrl
    public void CtrBranchAlignsOnlyTheDispatchArgument(uint branch, bool linked)
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage((entry, branch), (entry + 4, 0x4E800020));
        var code = new FunctionTranslator(image).Translate(entry).CxxCode;
        var invoke = linked ? "InvokeIndirectCpu" : "InvokeIndirectJump";
        Assert.Contains($"{invoke}(ctr & ~3u, ctx, &indirect_site);", code);
        Assert.DoesNotContain("ctr &= ", code);
        Assert.DoesNotContain("ctr = ctr &", code);
    }

    [Theory]
    [InlineData(0x48000063u, true)]
    [InlineData(0x48000062u, false)]
    [InlineData(0x41820063u, true)]
    [InlineData(0x41820062u, false)]
    public void BranchOutsideImageUsesRuntimeDispatch(uint branch, bool linked)
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage((entry, branch), (entry + 4, 0x4E800020));
        var result = new FunctionTranslator(image).Translate(entry);
        Assert.Empty(result.Instructions[0].BranchTargets);
        Assert.Contains(linked ? "InvokeIndirectCpu(96, ctx," : "InvokeIndirectJump(96, ctx,", result.CxxCode);
        Assert.DoesNotContain("InvokeDirectCpu<", result.CxxCode);
        var ir = result.LinearIr.Blocks.SelectMany(block => block.Instructions).ToArray();
        if (linked)
        {
            Assert.Equal(0x60, Assert.Single(ir.OfType<IrIndirectCall>()).Target.Constant);
            Assert.Contains(ir.OfType<IrAssign>(), assign => assign.Destination == "lr");
        }
        else
            Assert.Equal(0x60, Assert.Single(ir.OfType<IrIndirectJump>()).Target.Constant);
    }

    [Theory]
    [InlineData(0x00000000u, "opc_0")]
    [InlineData(0x04000000u, "opc_1")]
    [InlineData(0xEC000036u, "opc_59")]
    [InlineData(0x10000012u, "opc_4_9")]
    [InlineData(0x84000000u, "lwzu")]
    public void UnsupportedOpcodesBecomeAddressedRuntimeTraps(uint word, string mnemonic)
    {
        const uint entry = 0x80000000;
        var image = TranslatorCppTestHarness.CreateImage((entry, word), (entry + 4, 0x4E800020));
        var translator = new FunctionTranslator(image);
        var discovery = translator.Discover(entry);
        Assert.Equal(1, discovery.Metrics.UnsupportedInstructionCount);
        var lowered = translator.LowerCanonical(entry, discovery.Ssa.Function, TranslationOptions.Default);
        Assert.Equal(1, lowered.Metrics.UnsupportedInstructionCount);
        var result = translator.Translate(entry);
        Assert.Equal(1, result.Metrics.UnsupportedInstructionCount);
        Assert.Contains($"UNDEFINED(0x{entry:X8}u, 0x{word:X8}u, \"{mnemonic}", result.CxxCode);
    }

    [Theory]
    [InlineData(0x4D820021u)] // beqlrl
    [InlineData(0x4D820421u)] // bcctrl, BO=12 BI=2
    public void Discover_LinkedConditionalRegisterBranchUpdatesLrWhenNotTaken(uint branchWord)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, branchWord),
            (0x80001004, 0x7C6802A6), // mflr r3
            (0x80001008, 0x4E800020)); // blr
        var discovery = new FunctionTranslator(image).Discover(
            0x80001000,
            TranslationOptions.Default with { MaxBytes = 0x20 });

        var blocks = discovery.Ssa.Function.Blocks;
        var branch = Assert.Single(blocks.SelectMany(b => b.Instructions).OfType<IrBranch>());
        Assert.Equal("link_branch_80001004_80001004", branch.FalseLabel);

        var notTaken = Assert.Single(blocks, b => b.Label == branch.FalseLabel);
        var lrAssign = Assert.Single(notTaken.Instructions.OfType<IrAssign>());
        Assert.StartsWith("lr", lrAssign.Destination, StringComparison.Ordinal);
        Assert.Equal(unchecked((int)0x80001004u), lrAssign.Value.Constant);
        Assert.Equal("0x80001004", Assert.IsType<IrJump>(notTaken.Instructions[^1]).TargetLabel);
    }

    [Fact]
    public void Translate_PreservesFallthroughAfterDirectLinkBranch()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, 0x48001001), // bl 0x80002000
            (0x80001004, 0x80630048), // lwz r3, 0x48(r3)
            (0x80001008, 0x38800000), // li r4, 0
            (0x8000100C, 0x80630000), // lwz r3, 0(r3)
            (0x80001010, 0x48000FF0), // b 0x80002000
            (0x80002000, 0x4E800020)); // blr
        // Leaf inlining would otherwise splice the trivial (blr-only) 0x80002000
        // callee straight into the caller, eliding the direct-call boundary this
        // test exists to check the fallthrough ordering around.
        var result = new FunctionTranslator(image).Translate(
            0x80001000,
            TranslationOptions.Default with
            {
                MaxBytes = 0x20,
                EnableLeafInlining = false
            });

        var callIndex = result.CxxCode.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);
        var fallthroughIndex = result.CxxCode.IndexOf("MemoryInline::FlatRead32D<72>(r3)", StringComparison.Ordinal);

        Assert.True(callIndex >= 0, result.CxxCode);
        Assert.True(fallthroughIndex > callIndex);
        // 0x80001004 as an unsigned address rather than the signed decimal the
        // int-typed IR immediate used to print.
        Assert.Contains("ctx->lr = 0x80001004u;", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_KnownSiblingEntryBranchEmitsTailCallInsteadOfInliningBody()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, 0x48000020), // b 0x80001020
            (0x80001020, 0x38600007), // li r3, 7
            (0x80001024, 0x4E800020)); // blr
        // Leaf inlining would otherwise treat this unconditional branch to a
        // known sibling entry as an inlinable leaf; isolate the tail-call
        // boundary this test exists to check.
        var result = new FunctionTranslator(image).Translate(
            0x80001000,
            TranslationOptions.Default with
            {
                MaxBytes = 0x40,
                KnownFunctionEntryPoints = new HashSet<uint> { 0x80001000u, 0x80001020u },
                EnableLeafInlining = false
            });

        Assert.Single(result.Instructions);
        Assert.Contains("InvokeDirectCpu<0x80001020u>(ctx);", result.CxxCode, StringComparison.Ordinal);
        Assert.DoesNotContain("loc_80001020", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_UsesStackFastPathForLocallyProvenEabiSaveRestoreThunks()
    {
        const uint entry = 0x80001000;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry + 0x00, 0x9421FFC0), // stwu r1, -64(r1)
            (entry + 0x04, 0x39610040), // addi r11, r1, 64
            (entry + 0x08, EncodeB(entry + 0x08, 0x80021598, link: true)), // _savegpr_25
            (entry + 0x0C, 0x39610040), // addi r11, r1, 64
            (entry + 0x10, EncodeB(entry + 0x10, 0x800215E4, link: true)), // _restgpr_25
            (entry + 0x14, 0x38210040), // addi r1, r1, 64
            (entry + 0x18, 0x4E800020), // blr
            (0x80021600, 0x4E800020)); // end of _restgpr

        var result = new FunctionTranslator(image).Translate(
            entry,
            TranslationOptions.Default with { MaxBytes = 0x1C });

        Assert.Contains("MemoryInline::ResolveRangeHost((r11 + -28), 0, 28u, false, true)", result.CxxCode,
            StringComparison.Ordinal);
        Assert.Contains("MemoryInline::ResolveRangeHost((r11 + -28), 0, 28u, true, false)", result.CxxCode,
            StringComparison.Ordinal);
        Assert.DoesNotContain("MemoryInline::FlatWrite32D<-28>(r11", result.CxxCode,
            StringComparison.Ordinal);
        Assert.DoesNotContain("MemoryInline::FlatRead32D<-28>(r11", result.CxxCode,
            StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_KeepsEabiThunkOnGenericMemoryWithoutLocalStackProof()
    {
        const uint entry = 0x80001000;
        var image = TranslatorCppTestHarness.CreateImage(
            (entry + 0x00, 0x39630000), // addi r11, r3, 0
            (entry + 0x04, EncodeB(entry + 0x04, 0x80021598, link: true)), // _savegpr_25
            (entry + 0x08, 0x4E800020), // blr
            (0x800215B4, 0x4E800020)); // end of _savegpr

        var result = new FunctionTranslator(image).Translate(
            entry,
            TranslationOptions.Default with { MaxBytes = 0xC });

        Assert.Contains("MemoryInline::FlatWrite32D<-28>(r11", result.CxxCode,
            StringComparison.Ordinal);
        Assert.DoesNotContain("MemoryInline::FlatWriteRam32D<-28>(r11", result.CxxCode,
            StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_KnownSiblingEntryFallthroughEmitsTailCall()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, 0x38600007), // li r3, 7
            (0x80001004, 0x38800009), // li r4, 9
            (0x80001008, 0x4E800020)); // sibling continuation: blr
        var result = new FunctionTranslator(image).Translate(
            0x80001000,
            TranslationOptions.Default with
            {
                MaxBytes = 0x8,
                KnownFunctionEntryPoints = new HashSet<uint> { 0x80001000u, 0x80001008u }
            });

        Assert.Contains("InvokeDirectCpu<0x80001008u>(ctx);", result.CxxCode, StringComparison.Ordinal);
        Assert.Contains("return;", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_KnownConditionalBranchTargetRemainsLocalControlFlow()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, 0x2C030000), // cmpwi r3, 0
            (0x80001004, EncodeBc(12, 2, 0x10)), // beq 0x80001014
            (0x80001008, 0x38800001), // li r4, 1
            (0x8000100C, 0x4E800020), // blr
            (0x80001014, 0x38800002), // li r4, 2
            (0x80001018, 0x4E800020)); // blr
        var result = new FunctionTranslator(image).Translate(
            0x80001000,
            TranslationOptions.Default with
            {
                MaxBytes = 0x40,
                KnownFunctionEntryPoints = new HashSet<uint> { 0x80001000u, 0x80001014u }
            });

        Assert.Contains("loc_80001014", result.CxxCode, StringComparison.Ordinal);
        Assert.DoesNotContain("InvokeDirectCpu<0x80001014u>(ctx);", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_JumpTableKnownContinuationRemainsLocalControlFlow()
    {
        const uint entry = 0x80000000;
        const uint table = 0x80000100;
        const uint case0 = entry + 0x1C;
        const uint case1 = entry + 0x28;
        const uint common = entry + 0x34;

        var image = TranslatorCppTestHarness.CreateImage(
            (entry + 0x00, 0x28030002), // cmplwi r3, 2
            (entry + 0x04, 0x5463103A), // slwi r3, r3, 2
            (entry + 0x08, 0x3D808000), // lis r12, 0x8000
            (entry + 0x0C, 0x398C0100), // addi r12, r12, 0x100
            (entry + 0x10, 0x7C0C182E), // lwzx r0, r12, r3
            (entry + 0x14, 0x7C0903A6), // mtctr r0
            (entry + 0x18, 0x4E800420), // bctr
            (case0 + 0x00, 0x38600007), // li r3, 7
            (case0 + 0x04, 0x48000014), // b common
            (case1 + 0x00, 0x38600009), // li r3, 9
            (case1 + 0x04, 0x48000008), // b common
            (common + 0x00, 0x4E800020), // blr
            (table + 0x00, case0),
            (table + 0x04, case1),
            (table + 0x08, common));
        var result = new FunctionTranslator(image).Translate(
            entry,
            TranslationOptions.Default with
            {
                MaxBytes = 0x80,
                KnownFunctionEntryPoints = new HashSet<uint> { entry, case0, case1, common }
            });

        Assert.Contains("loc_80000034", result.CxxCode, StringComparison.Ordinal);
        Assert.DoesNotContain("InvokeDirectCpu<0x80000034u>(ctx);", result.CxxCode, StringComparison.Ordinal);
    }

    [Fact]
    public void Translate_ExternalConditionalBranchEmitsTailCallBlock()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (0x80001000, EncodeBc(12, 2, 0x1000)), // beq 0x80002000
            (0x80001004, 0x4E800020), // blr
            (0x80002000, 0x00000000));
        var result = new FunctionTranslator(image).Translate(
            0x80001000,
            TranslationOptions.Default with { MaxBytes = 0x8 });

        Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", result.CxxCode, StringComparison.Ordinal);
        Assert.DoesNotContain("synthetic missing target", result.CxxCode, StringComparison.Ordinal);
    }

    private static uint EncodeBc(uint bo, uint bi, int branchDelta, bool aa = false, bool lk = false)
        => (16u << 26) | (bo << 21) | (bi << 16) | ((((uint)branchDelta >> 2) & 0x3FFFu) << 2) | ((aa ? 1u : 0u) << 1) | (lk ? 1u : 0u);

    private static uint EncodeB(uint address, uint target, bool link = false)
        => (18u << 26) | ((target - address) & 0x03FFFFFCu) | (link ? 1u : 0u);

    public static TheoryData<uint[]> BoundedJumpTables() => new()
    {
        new uint[] // the shifted index is used past a compare of another value
        {
            0x2C040001, // cmpwi r4, 1
            0x28030002, // cmplwi r3, 2
            0x5464103A, // slwi r4, r3, 2
            0x3D808000, // lis r12, 0x8000
            0x398C0100, // addi r12, r12, 0x100
            0x7C0C202E, // lwzx r0, r12, r4
            0x7C0903A6, // mtctr r0
            0x4E800420  // bctr
        },
        new uint[] // the index is copied before that compare
        {
            0x28030002, // cmplwi r3, 2
            0x7C7F1B78, // mr r31, r3
            0x2C040001, // cmpwi r4, 1
            0x5460103A, // slwi r0, r3, 2
            0x3D808000, // lis r12, 0x8000
            0x398C0100, // addi r12, r12, 0x100
            0x7C0C002E, // lwzx r0, r12, r0
            0x7C0903A6, // mtctr r0
            0x4E800420  // bctr
        },
        new uint[] // the compare does not use cr0
        {
            0x28830002, // cmplwi cr1, r3, 2
            0x5463103A, // slwi r3, r3, 2
            0x3D808000, // lis r12, 0x8000
            0x398C0100, // addi r12, r12, 0x100
            0x7C0C182E, // lwzx r0, r12, r3
            0x7C0903A6, // mtctr r0
            0x4E800420  // bctr
        }
    };

    [Theory]
    [MemberData(nameof(BoundedJumpTables))]
    public void JumpTableBoundComesFromTheCompareOfItsIndex(uint[] prologue)
    {
        const uint entry = 0x80000000;
        const uint table = entry + 0x100;
        var memory = new List<(uint Address, uint Value)>();
        for (var i = 0; i < prologue.Length; ++i)
            memory.Add((entry + (uint)i * 4, prologue[i]));
        var cases = entry + (uint)prologue.Length * 4;
        for (var i = 0u; i < 3; ++i)
        {
            memory.Add((cases + i * 8, 0x38600007 + i)); // li r3, 7 + i
            memory.Add((cases + i * 8 + 4, 0x4E800020)); // blr
            memory.Add((table + i * 4, cases + i * 8));
        }

        var code = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(memory.ToArray())).Translate(
            entry,
            TranslationOptions.Default with
            {
                MaxBytes = 0x80,
                KnownFunctionEntryPoints = new HashSet<uint> { entry }
            }).CxxCode;

        Assert.Contains($"case 0x{cases + 16:X8}u:", code, StringComparison.Ordinal);
    }
}
