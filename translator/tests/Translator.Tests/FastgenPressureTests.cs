using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenPressureTests
{
    [Fact]
    public void PressurePlansHaveDistinctEntriesAndConsumeAllLiveValues()
    {
        var entries = new HashSet<uint>();
        var names = new HashSet<(string, int, bool)>();
        foreach (var plan in Plans())
        {
            Assert.True(names.Add((plan.Exercise.Name, plan.Live, plan.Jump)));
            Assert.True(entries.Add(plan.Address));
            if (plan.StateFree) Assert.True(entries.Add(plan.Caller));
            var instructions = Function(plan).Blocks.SelectMany(block => block.Instructions).OfType<IrBinary>().ToArray();
            var products = instructions.Where(i => i.Destination.StartsWith("product", StringComparison.Ordinal))
                .Select(i => i.Destination).ToArray();
            Assert.Equal(plan.Live, products.Length);
            foreach (var name in products)
                Assert.Contains(instructions, i => i.Op == "xor" && i.Right.RegisterName == name);
        }
        Assert.InRange(entries.Count, 1, 9999);
    }

    [Theory]
    [InlineData("base-int32-store", 0)]
    [InlineData("absolute-pair-copy", 0)]
    [InlineData("double-mul", 10)]
    [InlineData("add-False", 24)]
    [InlineData("blt-double", 10)]
    [InlineData("bge-True-True", 24)]
    [InlineData("early-store-2-False-12", 24)]
    [InlineData("independent-resolved-4-True", 10)]
    [InlineData("transfer-address-f64-forward-group", 5)]
    [InlineData("run-resolved-4-17", 24)]
    [InlineData("samples-merge-15-True", 10)]
    [InlineData("samples-double-32-False", 0)]
    [InlineData("stack-words-2-0-True", 10)]
    [InlineData("carry-shift-register", 4)]
    [InlineData("constant-span--8", 24)]
    [InlineData("transfer-address-f32-single-check", 5)]
    [InlineData("store-copy-read-2-12", 5)]
    [InlineData("native-r1-7-12-True", 0)]
    [InlineData("single-native-range-24", 0)]
    [InlineData("page-crossing-True", 24)]
    [InlineData("stack-stores-2-32-True", 0)]
    public void PressureLeavesHaveTranslatedCallers(string exercise, int live)
    {
        var plan = Plans().Single(p => p.Exercise.Name == exercise && p.Live == live && p.StateFree);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        Assert.Equal(new[] { plan.Address, plan.Caller }, bodies.Select(b => b.Address));
        var symbol = $"func_{plan.Address:X8}_statefree(";
        Assert.Contains("MKW_STATE_FREE_CALL " + symbol, bodies[0].Code);
        Assert.Contains(bodies[1].Code.Split('\n'), line => line.StartsWith("    ", StringComparison.Ordinal) &&
            line.Contains(symbol, StringComparison.Ordinal));
    }

    [Fact]
    public void CheckedCopiesKeepEachStoreIndependent()
    {
        var cases = FastgenTransferExercises.IndividualChecks()
            .Where(c => c.Exercise.Name.StartsWith("store-copy-read-", StringComparison.Ordinal)).ToArray();
        Assert.Equal(6, cases.Length);
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int offset in new[] { 0, 12 })
        {
            var example = Assert.Single(cases, c => c.Exercise.Name == $"store-copy-read-{width}-{offset}");
            var ops = example.Exercise.Ops;
            var store = Assert.Single(ops.OfType<IrStore>(), s => s.Address.Base == "r3");
            Assert.Equal(width, store.SizeBytes);
            Assert.Equal(offset, store.Address.Offset);
            Assert.Same(ops[0], store);
            Assert.Equal("r3", Assert.IsType<IrLoad>(ops[^1]).Address.Base);
        }
    }

    [Fact]
    public void JumpFillsExerciseBothSidesOfThePageCheck()
    {
        var plans = Plans().Where(p => p.Jump && p.Live == 0).ToArray();
        foreach (var (name, offset) in new[] { ("page-crossing-False", 4088), ("page-inside-jump", 0) })
        {
            var plan = Assert.Single(plans, p => p.Exercise.Name == name);
            var origin = Assert.IsType<IrBinary>(plan.Exercise.Ops[1]);
            Assert.Equal((long)offset, origin.Right.Constant!.Value & 4095);
            Assert.Equal(Enumerable.Range(0, 12).Select(i => i * 4),
                plan.Exercise.Ops.OfType<IrStore>().Select(s => s.Address.Offset));
        }
    }

    [Theory]
    [InlineData(1)]
    [InlineData(2)]
    [InlineData(4)]
    public void StackFallbacksWrapOnlyTheSpanAndRestoreTheStack(int width)
    {
        var plans = Plans().Where(p => p.StateFree).ToArray();
        foreach (bool wrap in new[] { false, true })
        foreach (int count in new[] { 2, 14, 32 })
        {
            var plan = Assert.Single(plans, p => p.Exercise.Name == $"stack-stores-{width}-{count}-{wrap}");
            var ops = plan.Exercise.Ops;
            var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            var saved = Assert.IsType<IrAssign>(ops[0]);
            var restored = Assert.IsType<IrAssign>(ops[^1]);
            Assert.Equal("r1", saved.Value.RegisterName);
            Assert.Equal("r1", restored.Destination);
            Assert.Equal(saved.Destination, restored.Value.RegisterName);
            var origin = Assert.Single(ops.OfType<IrBinary>(), op => op.Op == "or");
            var stores = ops.OfType<IrResolvedStore>().ToArray();
            Assert.Equal(count, stores.Length);
            foreach (uint low in new uint[] { 0, 4 })
            {
                var start = unchecked((uint)origin.Right.Constant!.Value) | low;
                Assert.Equal(wrap, (long)start + span.Length - 1 > uint.MaxValue);
                foreach (var store in stores)
                {
                    var address = unchecked(start + (uint)store.RangeOffset);
                    Assert.Equal(0L, address % width);
                    Assert.True((long)address + width - 1 <= uint.MaxValue);
                }
            }
            var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
            var code = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).First().Code;
            Assert.Contains($"ResolveStackRangeHost(r1, {span.Length}u)", code);
            Assert.Contains($"ResolveStackRangeHost(cached_r1, {span.Length}u)", code);
            Assert.Contains($"WriteResolved{width * 8}(guest_range_0,", code);
        }
    }

    [Fact]
    public void StackRegisterStoresFinishBeforePressureInBothBodies()
    {
        var plans = Plans().Where(p => p.StateFree && p.Live == 24).ToArray();
        foreach (bool wrap in new[] { false, true })
        foreach (int width in new[] { 1, 2, 4 })
        {
            var plan = Assert.Single(plans, p => p.Exercise.Name == $"register-stack-{width}-{wrap}");
            var ops = plan.Exercise.Ops;
            var origin = Assert.Single(ops.OfType<IrBinary>(), b => b.Op == "or");
            Assert.Equal(wrap ? -8L : 0x80502000L, origin.Right.Constant);
            Assert.Equal(8 + width, Assert.Single(ops.OfType<IrResolveGuestMemoryRange>()).Length);
            var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
            var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
            var source = bodies[0].Code;
            int split = source.IndexOf($"MKW_STATE_FREE_CALL func_{plan.Address:X8}_statefree(", StringComparison.Ordinal);
            Assert.True(split > 0);
            Check(source[..split], "");
            Check(source[split..], "cached_");
            Assert.Contains($"func_{plan.Address:X8}_statefree(", bodies[1].Code);

            void Check(string body, string prefix)
            {
                string Value(int r) => width == 4 ? $"{prefix}r{r}" : $"static_cast<uint{width * 8}_t>({prefix}r{r})";
                string write = $"WriteResolved{width * 8}(guest_range_0, ";
                Assert.Contains($"ResolveStackRangeHost({prefix}r1, {8 + width}u)", body);
                Assert.Contains($"{write}0u, {prefix}r1, {Value(4)})", body);
                Assert.Contains($"{write}8u, ({prefix}r1 + 8), {Value(5)})", body);
                int restore = body.IndexOf($"{prefix}r1 = saved_stack_0;", StringComparison.Ordinal);
                Assert.True(restore > body.IndexOf($"{write}8u,", StringComparison.Ordinal));
                Assert.True(body.IndexOf("product0_0 = (", StringComparison.Ordinal) > restore);
            }
        }
    }

    [Fact]
    public void StackPairSavesRunBeforeSetjmpAndRestoreAfterLanding()
    {
        var previous = GuestJumps.Current;
        try
        {
            GuestJumps.Current = new GuestJumps([0x80004040], [], []);
            foreach (bool wrap in new[] { false, true })
            {
                var plan = Plans().Single(p => p.Jump && p.Exercise.Name == $"jump-stack-pair-{wrap}");
                var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
                var code = Assert.Single(Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan)).Code;
                int save = code.IndexOf("relative_0 = (r30 - r1);", StringComparison.Ordinal);
                int mark = code.IndexOf("jump_frame.Mark(ctx)", StringComparison.Ordinal);
                int change = code.IndexOf($"r1 = {(wrap ? -4L : 0x80502000L)};", StringComparison.Ordinal);
                Assert.True(save >= 0 && mark > save && change > mark);
                Assert.Contains("ResolveStackRangeHost(r1, 8u)", code);
                Assert.Contains("WriteResolvedPair32(guest_range_0,", code);
                Assert.Contains("WriteResolved32(guest_range_0, 0u, r1, r30)", code);
                Assert.Contains("WriteResolved32(guest_range_0, 4u, (r1 + 4), r31)", code);
                Assert.True(code.IndexOf("r1 = saved_stack_0;", StringComparison.Ordinal) >
                    code.IndexOf("WriteResolved32(guest_range_0, 4u,", StringComparison.Ordinal));
            }
        }
        finally
        {
            GuestJumps.Current = previous;
        }
    }

    [Fact]
    public void CrossingFillsSpanTwoPagesWithAlignedElements()
    {
        foreach (var (width, constant) in new[] { (4, false), (1, true), (2, true), (4, true) })
        foreach (bool resolved in new[] { false, true })
        foreach (bool crossing in new[] { false, true })
        {
            var ops = FastgenBackendCorpus.AscendingFill(resolved, 12, crossing, width, constant);
            var mask = Assert.IsType<IrBinary>(ops[0]);
            var origin = Assert.IsType<IrBinary>(ops[1]);
            Assert.Equal("and", mask.Op);
            Assert.Equal(0L, mask.Right.Constant!.Value & 4095);
            Assert.Equal("or", origin.Op);
            long start = origin.Right.Constant!.Value & 4095;
            var offsets = resolved
                ? ops.OfType<IrResolvedStore>().Select(s => s.RangeOffset)
                : ops.OfType<IrStore>().Select(s => s.Address.Offset);
            Assert.Equal(Enumerable.Range(0, 12).Select(i => i * width), offsets);
            Assert.Equal(0L, start % width);
            Assert.Equal(crossing, start + 12 * width > 4096);
        }
    }

    [Fact]
    public void AutomaticSampleReadsAndExplicitNativeWritesHaveSeparateRanges()
    {
        var plan = Plans().Single(p => p.Exercise.Name == "single-native-range-24" && p.StateFree);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).First().Code;
        foreach (string prefix in new[] { "", "cached_" })
        {
            Assert.Contains($"guest_range_0 = MemoryInline::ResolveRangeHost({prefix}r4, 0, 196u, true, false);", code);
            Assert.Contains($"guest_range_1 = MemoryInline::ResolveRangeHost(({prefix}r3 + 16), 0, 4u, false, true);", code);
            Assert.Contains($"WriteResolvedFloat32Native(guest_range_1, 0u, ({prefix}r3 + 16), fpr_single_1);", code);
        }
        Assert.DoesNotContain("WriteResolvedFloat32Native(guest_range_0", code);
    }

    [Fact]
    public void NativeSinglesFeedEveryStoreFromTheRoundedResult()
    {
        var plan = Plans().Single(p => p.Exercise.Name == "native-r3-7-0-False" && p.StateFree);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var code = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).First().Code;
        foreach (var op in new[] { "Fadds", "Fsubs", "Fmuls", "Fdivs" })
            Assert.Contains($"Ppc{op}SingleInline(", code, StringComparison.Ordinal);
        for (int i = 0; i < 7; i++)
            Assert.Contains($"MemoryInline::FlatWriteFloat32NativeD<{16 + i * 4}>(r3, fpr_single_1);",
                code, StringComparison.Ordinal);
    }

    [Fact]
    public void FloatingSamplesAreConsumedAfterTheOperation()
    {
        var exercise = FastgenOperandExercises.Floating([15]).Single(e => e.Name == "samples-paired-15-True");
        int first = Array.FindIndex(exercise.Ops, op => op is IrCall);
        int last = Array.FindLastIndex(exercise.Ops, op => op is IrCall);
        Assert.True(first > 0 && last > first);
        var saved = exercise.Ops[..first].OfType<IrAssign>().Select(op => op.Destination).ToArray();
        Assert.Equal(15, saved.Length);
        Assert.Equal(saved, exercise.Ops[(last + 1)..].OfType<IrBinary>().Select(op => op.Right.RegisterName));
    }

    [Fact]
    public void FillRunsCoverShortAndLongContiguousTransfers()
    {
        var exercises = FastgenTransferExercises.All().ToDictionary(e => e.Name);
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int count in new[] { 2, 4, 7, 17 })
        {
            var ops = exercises[$"run-resolved-{width}-{count}"].Ops;
            var span = Assert.Single(ops.OfType<IrResolveGuestMemoryRange>());
            Assert.Equal(count * width, span.Length);
            var stores = ops.OfType<IrResolvedStore>().ToArray();
            Assert.Equal(Enumerable.Range(0, count).Select(i => width * i), stores.Select(s => s.RangeOffset));
            Assert.All(stores, s =>
            {
                Assert.Equal(span.MinOffset + s.RangeOffset, s.OriginalAddress.Offset);
                Assert.Equal(width, s.SizeBytes);
                Assert.Equal(stores[0].Source, s.Source);
            });
        }
    }

    [Fact]
    public void SeparateGuardsHaveOneAccessEach()
    {
        var exercises = FastgenPressureExercises.All().Where(e => e.Name.StartsWith("independent-resolved-",
            StringComparison.Ordinal)).ToArray();
        Assert.Equal(4, exercises.Length);
        foreach (var exercise in exercises)
        {
            var guards = exercise.Ops.OfType<IrResolveGuestMemoryRange>().ToArray();
            var stores = exercise.Ops.OfType<IrResolvedStore>().ToArray();
            Assert.True(guards.Length > 12);
            Assert.Equal(guards.Length, stores.Length);
            foreach (var guard in guards)
            {
                var access = Assert.Single(stores, s => s.Range == guard.Destination);
                Assert.Equal(guard.MinOffset, access.OriginalAddress.Offset);
                Assert.Equal(guard.Length, access.SizeBytes);
                Assert.Equal(0, access.RangeOffset);
            }
        }
    }

    [Fact]
    public void ExportPressureCorpus()
    {
        var root = Environment.GetEnvironmentVariable("WIICOMPILED_FASTGEN_PRESSURE");
        if (string.IsNullOrWhiteSpace(root)) return;

        FastgenCoverageTests.Export(root, Emit);
        var rows = File.ReadLines(Path.Combine(root, "build_shards", "fastgen.tsv")).Skip(1)
            .Select(line => line.Split('\t')).Where(row => row[0] is "base" or "shared")
            .Select(row => (Kind: row[1], Symbol: row[3])).ToHashSet();
        Assert.InRange(rows.Count(row => row.Kind is "function" or "variant"), 1, 9999);
        foreach (var plan in Plans())
        {
            Assert.Contains(("function", $"func_{plan.Address:X8}"), rows);
            if (!plan.StateFree) continue;
            Assert.Contains(("variant", $"func_{plan.Address:X8}_statefree"), rows);
            Assert.Contains(("function", $"func_{plan.Caller:X8}"), rows);
        }
    }
}
