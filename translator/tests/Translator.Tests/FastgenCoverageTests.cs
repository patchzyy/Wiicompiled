using System.Text;
using System.Text.RegularExpressions;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Build;
using Translator.Core.CodeGen;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Translation;

namespace Translator.Tests;

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenCoverageTests
{
    private const uint Start = MemoryLayout.RamBase + 0x4000;
    private const uint Return = 0x4E800020;
    private const uint Stride = 64;

    // sweep the decoder's opcode fields, retaining a representative of each operand form.
    private static IEnumerable<uint> Instructions()
    {
        var forms = new HashSet<(uint Primary, string Mnemonic, string Operands, uint Flags)>();
        uint[] registers = [0x00832800, 0x00830000, 0x00802800, 0x00800000, 0x02842800, 0x00842000];
        for (uint primary = 0; primary < 64; ++primary)
        {
            if (primary is 16 or 18) continue;
            var extended = primary is 4 or 19 or 31 or 59 or 63;
            for (uint encoding = 0; encoding < (extended ? 2048u : 2u); ++encoding)
            foreach (var fields in registers)
            {
                var low = extended ? encoding : encoding + 12;
                var word = (primary << 26) | fields | low;
                if (!BroadwayInstructionSet.Contains(word)) continue;
                var instruction = PpcDecoder.Decode(Start, word);
                var operands = string.Join(',', instruction.Operands.Select(operand => operand.GetType().Name));
                var flags = primary switch
                {
                    4 when ((low >> 1) & 63) is 6 or 7 or 38 or 39 => low >> 7,
                    19 or 31 => low,
                    4 or 59 or 63 => low & 63,
                    _ => 0u
                };
                if (forms.Add((primary, instruction.Mnemonic, operands, flags))) yield return word;
            }
        }

        // conditional branch, link, counter and condition-register aliases.
        for (uint bo = 0; bo < 32; ++bo)
        for (uint bi = 0; bi < 5; ++bi)
        for (uint link = 0; link < 2; ++link)
        {
            var fields = (bo << 21) | (bi << 16) | link;
            yield return 0x40000008 | fields;
            yield return 0x4C000020 | fields;
            if (BroadwayInstructionSet.Contains(0x4C000420 | fields)) yield return 0x4C000420 | fields;
        }
        yield return 0x48000008;
        yield return 0x48000001 | Stride;
        yield return 0x4800000A;
        yield return 0x4800000B;
        yield return 0x4182000A;
        yield return 0x4182000B;
        yield return 0x60000000;

        // zero offset, signed displacement, zero base and stack-relative memory.
        for (uint primary = 32; primary <= 55; ++primary)
        foreach (uint fields in new uint[] { 0x00830000, 0x0083FFF0, 0x00800010, 0x00810010 })
        {
            var word = (primary << 26) | fields;
            if (BroadwayInstructionSet.Contains(word)) yield return word;
        }

        foreach (uint primary in new uint[] { 56, 57, 60, 61 })
        for (uint control = 0; control < 16; ++control)
            yield return (primary << 26) | 0x00830008 | (control << 12);

        // signed and unsigned immediates, including the high-half boundary and zero.
        foreach (uint primary in new uint[] { 3, 7, 8, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29 })
        foreach (uint immediate in new uint[] { 0, 1, 0x7FFF, 0x8000, 0xFFFF })
            yield return (primary << 26) | 0x00830000 | immediate;
        foreach (uint primary in new uint[] { 20, 21, 23 })
        foreach (uint shift in new uint[] { 0, 1, 31 })
        foreach (var (begin, end) in new (uint, uint)[] { (0, 31), (31, 0), (24, 7), (5, 5), (4, 27) })
        for (uint record = 0; record <= 1; ++record)
            yield return (primary << 26) | 0x00830000 | (shift << 11) | (begin << 6) | (end << 1) | record;

        foreach (uint spr in new uint[] { 1, 8, 9, 26, 27, 268, 269, 912, 919, 1008, 1009, 920 })
        {
            var fields = ((spr & 31) << 16) | ((spr >> 5) << 11);
            yield return 0x7C8002A6 | fields;
            yield return 0x7C8003A6 | fields;
        }
    }

    private static IEnumerable<uint[]> Programs()
    {
        // save, save context and restore through three callees in the next slots.
        yield return [0x48000041, 0x4800007D, 0x480000B9, Return];
        yield return [Return];
        yield return [Return];
        yield return [Return];
        yield return [0x4BFFFFC1, Return];
        foreach (var word in Instructions().Distinct())
            yield return [word, Return, Return];

        // sequences exercise optimizations that cannot trigger on a single instruction.
        yield return [0x4800000C, 0x8C040001, 0x9C060001, 0x34A5FFFF, 0x4082FFF4, Return];
        yield return [0x4800000C, 0x8C04FFFF, 0x9C06FFFF, 0x34A5FFFF, 0x4082FFF4, Return];
        yield return [0x9421FFE0, 0x93E10018, 0xD8210008, 0xC8410008, 0x83E10018, 0x38210020, Return];
        // both successors overwrite cr0, making the comparison available for branch fusion.
        foreach (uint branch in new uint[] { 0x4082000C, 0x4182000C, 0x4181000C, 0x4081000C, 0x4180000C, 0x4080000C })
        foreach (uint compare in new uint[] { 0xFC011000, 0x7C032000, 0x7C032040, 0x7C053040, 0x7C074040 })
            yield return [compare, branch, 0x2C040000, Return, 0x2C050000, Return];
        yield return [0x93010008, 0x9321000C, 0x93410010, 0x93610014, 0x93810018, 0x93A1001C, 0x93C10020, 0x93E10024, Return];
        yield return [0x83010008, 0x8321000C, 0x83410010, 0x83610014, 0x83810018, 0x83A1001C, 0x83C10020, 0x83E10024, Return];
        yield return [0xDB010008, 0xDB210010, 0xDB410018, 0xDB610020, 0xDB810028, 0xDBA10030, 0xDBC10038, 0xDBE10040, Return];
        yield return [0xCB010008, 0xCB210010, 0xCB410018, 0xCB610020, 0xCB810028, 0xCBA10030, 0xCBC10038, 0xCBE10040, Return];
        yield return [0x3C60CC01, 0x98838000, 0x90A38000, 0xB0C38000, 0xD0238000, Return];
        yield return [0x3C60CC01, 0xB0838000, Return];
        yield return [0x3C60CC01, 0x38000040, 0x98038000, 0x38000080, 0x90838000, 0x90038000, Return];
        yield return [0x3C60CC00, 0x80836000, 0x90836000, Return];
        // keep both operands and the result live in native float registers through stfs.
        yield return [0xEC6100B2, 0xD0630000, Return];
        yield return [0xC0430004, 0xEC6100B2, 0xD0630000, Return];
        yield return [0xFC400818, 0xEC6100B2, 0xD0630000, Return];
        foreach (uint offset in new uint[] { 0, 8, 16 })
            yield return [0xC0230000 | offset, 0xC0430004 | offset, 0xEC61102A, 0xD0640000 | offset, Return];
        yield return [0x7C6103A6, 0x7C8903A6, 0x7CA102A6, 0x7CC902A6, Return];
        yield return [0x7C6103A6, 0x7C8903A6, Return];
        foreach (var word in PairedOperations())
        {
            // the second ps_add consumes f4 as a pair, even when the store needs a GQR guard.
            yield return [0xE0230000, 0xE0430008, 0xE0630010, word, 0x10A4082A, 0xF0A30018, Return];
            yield return [0xE0210008, 0xE0410010, 0xE0610018, word, 0x10A4082A, 0xF0A10020, Return];
        }
        yield return [0xE0230000, 0xE0430008, 0x1061102A, 0xF0630010, Return];
        yield return [0xE0240000, 0xF0240008, 0xE0240010, Return];
        yield return [0xFC20081E, 0xD8210008, 0x8061000C, Return];
        yield return [0x48000001 | Stride, Return];
        yield return [0xCBE30008, Return];
        yield return [0x7C0802A6, 0x90010004, 0x48000039, 0x80010004, 0x7C0803A6, Return];
        yield return [0x38630001, Return];
        // stw or sth to a device between two ordinary word stores.
        foreach (var device in new uint[] { 0x90C56000, 0xB0C56000 })
            yield return [0x3C609000, 0x3CA0CC00, 0x90830100, device, 0x90E30104, Return];
    }

    private static IEnumerable<uint> PairedOperations()
    {
        // f4 = op(f1, f2, f3). reserved A, B or C fields must stay zero.
        const uint dest = 0x10800000, a = 1 << 16, b = 2 << 11, c = 3 << 6;
        foreach (uint xo in new uint[] { 40, 72, 136, 264 })
            yield return dest | b | (xo << 1);
        foreach (uint xo in new uint[] { 18, 20, 21, 528, 560, 592, 624 })
            yield return dest | a | b | (xo << 1);
        foreach (uint xo in new uint[] { 12, 13, 25 })
            yield return dest | a | c | (xo << 1);
        foreach (uint xo in new uint[] { 10, 11, 14, 15, 23, 28, 29, 30, 31 })
            yield return dest | a | b | c | (xo << 1);
    }

    [Fact]
    public void SyntheticBroadwayProgramsReachTheShardWriter() =>
        Export(Environment.GetEnvironmentVariable("WIICOMPILED_FASTGEN_CORPUS"));

    [Theory]
    [InlineData(0xC8830000u, "lfd")]
    [InlineData(0xCC830000u, "lfdu")]
    [InlineData(0x7C832CAEu, "lfdx")]
    [InlineData(0x7C832CEEu, "lfdux")]
    public void BroadwayDoublewordLoadsUseTheFloatingHelper(uint word, string mnemonic)
    {
        Assert.Equal(mnemonic, PpcDecoder.Decode(Start, word).Mnemonic);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((Start, word), (Start + 4, Return)));
        var result = translator.Translate(Start, new TranslationOptions(EnableLeafInlining: false));
        Assert.Equal(0, result.Metrics.UnsupportedInstructionCount);
        Assert.Contains("f4.d = MemoryInline::FlatReadFloat64(", result.CxxCode);
        Assert.DoesNotContain("MemoryInline::FlatRead64", result.CxxCode);
    }

    internal delegate IEnumerable<(uint Address, string Code)> ExtraBodies(
        FunctionTranslator translator, TranslationOptions options);

    internal static void Export(string? export, ExtraBodies? additional = null)
    {
        var scratch = string.IsNullOrWhiteSpace(export) ? Directory.CreateTempSubdirectory("fastgen-") : null;
        var previous = GuestJumps.Current;
        var previousThunks = GuestSaveRestoreThunks.Current;
        try
        {
            var map = FastgenCallCorpus.Map();
            GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.FromFunctionMap(map);
            GuestJumps.Current = new GuestJumps([Start + Stride], [Start + 3 * Stride], [Start + 2 * Stride]);
            var root = scratch?.FullName ?? Path.GetFullPath(export!);
            Directory.CreateDirectory(root);
            Assert.Empty(Directory.EnumerateFileSystemEntries(root));
            WriteCorpus(root, map, additional);
        }
        finally
        {
            GuestJumps.Current = previous;
            GuestSaveRestoreThunks.Current = previousThunks;
            scratch?.Delete(recursive: true);
        }
    }

    private static void WriteCorpus(string root, FunctionMap map, ExtraBodies? additional)
    {
        var runtime = Path.Combine(ProjectPathsForTests.FindRepositoryRoot(), "runtime", "src");
        var natives = RuntimeNativeIndexBuilder.Build(runtime).WithNativeCallCatalog(runtime).Bind(map);
        var standard = new TranslationOptions(EnableLeafInlining: false);
        var sweep = Programs().Select((words, index) =>
            (Address: Start + (uint)index * Stride, Words: words, Options: standard)).ToArray();
        Assert.All(sweep, p => Assert.True(p.Words.Length * 4 <= Stride));
        var increment = sweep.Single(p => p.Words is [0x38630001, Return]).Address;
        var leaves = new Dictionary<uint, string>
        {
            [increment] = "increment",
            [sweep.Single(p => p.Words is [0x7C6103A6, 0x7C8903A6, Return]).Address] = "write_xer_ctr",
            [FastgenModCorpus.Increment] = "patched_increment"
        };
        foreach (var (address, symbol, _) in FastgenCallCorpus.Variants)
            leaves.Add(address, symbol);
        var programs = sweep.Concat(FastgenCallCorpus.Programs(leaves))
            .Concat(FastgenHelperCorpus.Programs()).Concat(FastgenModCorpus.Programs())
            .Concat(FastgenFusedCorpus.Programs()).Concat(FastgenPairedCorpus.Programs()).ToArray();
        var memory = programs.SelectMany(program => program.Words.Select((word, index) =>
            (program.Address + (uint)index * 4, word))).Concat(FastgenCallCorpus.Table).ToArray();
        Assert.Equal(memory.Length, memory.Select(pair => pair.Item1).Distinct().Count());
        var image = TranslatorCppTestHarness.CreateImage(memory);
        var translator = new FunctionTranslator(image);
        var guarded = new FunctionTranslator(image, guardCode: true);
        var entries = programs.Select(p => p.Address).ToHashSet();
        var common = FastgenCallCorpus.WithContracts(translator, natives, entries, leaves);
        var interfaces = new Dictionary<uint, GuestAbiContract>(common.StateFreeAbiContracts!);
        var functions = Directory.CreateDirectory(Path.Combine(root, "functions")).FullName;
        var metadata = new List<BaseTranslationFunctionMetadata>();
        var sources = new List<TranslationSourceBundleEntry>();
        var instructions = new List<string>();
        // emit leaves before their callers so every prototype uses the final register masks.
        foreach (var (address, words, options) in programs.OrderByDescending(p => leaves.ContainsKey(p.Address)))
        {
            var instruction = PpcDecoder.Decode(address, words[0]);
            Assert.True(BroadwayInstructionSet.Contains(instruction.Word), instruction.ToString());
            var configured = options with
            {
                KnownFunctionEntryPoints = options.KnownFunctionEntryPoints is null ? entries :
                    entries.Union(options.KnownFunctionEntryPoints).ToHashSet(),
                GuestAbiContracts = options.GuestAbiContracts ?? common.GuestAbiContracts,
                StateFreeAbiContracts = options.StateFreeAbiContracts ?? interfaces,
                StateFreeCallSymbols = options.StateFreeCallSymbols ?? common.StateFreeCallSymbols
            };
            if (leaves.TryGetValue(address, out var name))
                configured = configured with { PreferredName = name, EmitStateFreeLeafVariant = true };
            var result = (address >= 0x80100000 ? guarded : translator).Translate(address, configured);
            if (name is not null)
            {
                var facts = Assert.IsType<GuestStateFreeEmissionFacts>(result.Emission?.StateFree);
                Assert.Equal(name + "_statefree", facts.Symbol);
                Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(facts.Contract), facts.Symbol);
                interfaces[address] = facts.Contract;
            }
            Assert.Contains(result.Instructions, decoded => decoded.Address == address && decoded.Word == instruction.Word);
            Assert.Empty(result.Metrics.MissingInstructions);
            Assert.Equal(0, result.Metrics.UnsupportedInstructionCount);
            Assert.Contains("MKW_TRANSLATED_ENTRY(", result.CxxCode);
            if (words[0] == 0x3820FFDC) // li r1,-36
            {
                Assert.Contains("ResolveStackRangeHost((r1 + 16), 32u)", result.CxxCode);
                var grouped = (words[1] >> 21 & 31) == 24;
                var operation = words[1] >> 26 == 36 ? "Write" : "Read";
                Assert.Contains(operation + (grouped ? "StackGprs<8>(" : "ResolvedPair32("), result.CxxCode);
            }
            if (words is [0x90610010, 0x90810014, .., 0x9141002C, Return])
            {
                Assert.Contains("ResolveStackRangeHost((r1 + 16), 32u)", result.CxxCode);
                Assert.Contains("WriteResolvedPair32(guest_range_0, 0u,", result.CxxCode);
                Assert.Contains("WriteResolvedPair32(guest_range_0, 24u,", result.CxxCode);
            }
            if (words[0] is 0x3820FF78 or 0x38201000 or 0x3C208050)
            {
                Assert.Contains("ResolveStackRangeHost((r1 + 72), 136u)", result.CxxCode);
                Assert.Contains("PpcSaveStackFprsInline(guest_range_0", result.CxxCode);
                if (words[0] == 0x3C208050)
                {
                    Assert.Contains("MemoryInline::ResolvePsqPairHostD<160>(r1_psq_tmp_3)", result.CxxCode);
                    Assert.Contains("PpcSaveStackFprsInline(guest_range_0 + 80u, stack_pairs, {f28.d, f29.d, f30.d, f31.d})", result.CxxCode);
                }
            }
            if (words is [0x3820FFC0, 0xBC810010, Return])
            {
                Assert.Contains("ResolveStackRangeHost((r1 + 16), 112u)", result.CxxCode);
                Assert.Contains("WriteResolved32(guest_range_0, 0u, (r1 + 16), r4)", result.CxxCode);
            }
            if (words is [0x3C609000, 0x3CA0CC00, 0x90830100, var device, 0x90E30104, Return])
            {
                var writer = device == 0x90C56000 ? "FlatWrite32D" : "FlatWrite16D";
                var before = result.CxxCode.IndexOf("FlatWriteRam32D<256>", StringComparison.Ordinal);
                var middle = result.CxxCode.IndexOf($"{writer}<24576>", StringComparison.Ordinal);
                var after = result.CxxCode.IndexOf("FlatWriteRam32D<260>", StringComparison.Ordinal);
                Assert.True(before >= 0 && before < middle && middle < after, result.CxxCode);
            }
            if (address == Start)
            {
                Assert.Contains($"jump_frame.TakeLanding(ctx, 0x{address:X8}u)", result.CxxCode);
                Assert.Contains("jump_frame.Mark(ctx);", result.CxxCode);
                Assert.Contains("jump_frame.MarkContext(ctx);", result.CxxCode);
                Assert.Contains("InvokeGuestLongjmp<", result.CxxCode);
            }
            instructions.Add($"{address:X8}\t{instruction.Word:X8}\t{instruction.Mnemonic}");
            var entry = BaseTranslationFunctionMetadata.FromTranslation(functions,
                Path.Combine(functions, $"func_{address:X8}.cpp"), result);
            metadata.Add(entry);
            sources.Add(new TranslationSourceBundleEntry(address, entry.RelativePath, result.CxxCode, entry.Sha256, entry.Size));
        }

        var extra = FastgenHelperCorpus.ExtraFunctions().Concat(FastgenCanonicalCorpus.Emit(translator))
            .Concat(FastgenFusedCorpus.ExtraFunctions()).Concat(FastgenEmissionCorpus.Emit(translator));
        if (additional is not null)
            extra = extra.Concat(additional(translator, common with { StateFreeAbiContracts = interfaces }));
        foreach (var (address, code) in extra)
        {
            Assert.True(entries.Add(address), $"duplicate synthetic function at 0x{address:X8}");
            var bytes = Encoding.UTF8.GetBytes(code);
            var entry = new BaseTranslationFunctionMetadata($"func_{address:X8}.cpp", bytes.LongLength,
                ChecksumUtilities.Sha256Hex(bytes), address, []);
            metadata.Add(entry);
            sources.Add(new TranslationSourceBundleEntry(address, entry.RelativePath, code, entry.Sha256, entry.Size));
        }

        File.WriteAllLines(Path.Combine(root, "instructions.tsv"), instructions);
        File.WriteAllLines(Path.Combine(root, "expected_ends.tsv"), FastgenHelperCorpus.ExpectedEnds());
        File.WriteAllText(Path.Combine(root, "disabled_natives.txt"), "");
        var symbolsPath = Path.Combine(root, "guest_symbols_translated.inc");
        var ambiguous = FunctionMap.Parse(["80080300 EGG::ScnRenderer::CreatePath", "80080304 EGG::ScnRenderer::CreatePath"], "synthetic");
        var error = Assert.Throws<InvalidDataException>(() =>
            RuntimeConfigGenerator.WriteTranslatedGuestSymbols(symbolsPath, natives, ambiguous));
        Assert.Contains("EGG::ScnRenderer::CreatePath at 0x80080300 and 0x80080304", error.Message);
        RuntimeConfigGenerator.WriteTranslatedGuestSymbols(symbolsPath, natives, map);
        var bindings = RuntimeConfigGenerator.WriteGuestSymbols(Path.Combine(root, "guest_symbols.inc"), natives, map);
        var dol = SyntheticDolFactory.Create(Start, sections: [SyntheticDolFactory.Text(0, Start, Return)]);
        GameDataFile.Write(Path.Combine(root, GameDataFile.FileName), new GameDataInputs("TESP01",
            new BootRegisters(0x80500000, 0x80310000, 0x80300000), dol, [], bindings, map, []));
        var dspCount = FastgenDspCorpus.Generate(root);

        var path = Path.Combine(root, "base_translation_output.json");
        // translate-mod reads a copy of this metadata in the mod project.
        var bundle = Path.Combine(root, "base_translation_sources.bin");
        TranslationSourceBundle.Write(bundle, sources);
        var output = BaseTranslationOutputMetadata.Create(metadata, TranslationQualityMetadata.Clean, "synthetic", bundle);
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(path, output);
        var shards = Path.Combine(root, "build_shards");
        var shardOptions = new TranslatedBuildShardOptions(path, functions, shards, runtime, BaseShardCount: 8,
            NativeIndex: natives);
        TranslatedBuildShardEmitter.Emit(FastgenModCorpus.Configure(shardOptions, root), output,
            TranslationSourceBundle.FromEncodedEntries(sources));
        FastgenModCorpus.Verify(root);
        FastgenPairedCorpus.Verify(root);
        FastgenEmissionCorpus.CheckPublicRegistration(root, shardOptions);
        var manifest = File.ReadAllLines(Path.Combine(shards, "fastgen.tsv"));
        Assert.Equal(Enumerable.Range(0, dspCount).Select(i => $"shared\tdsp\tdsp_programs.cpp\t{i}"),
            manifest.Where(row => row.Contains("\tdsp\t", StringComparison.Ordinal)));
        Assert.Contains(manifest, line => line.Contains("\talias\t") && line.EndsWith($"\tfunc_{increment:X8}", StringComparison.Ordinal));
        Assert.Contains(manifest, line => line.Contains("\tvariant\t") && line.EndsWith("\tincrement_statefree", StringComparison.Ordinal));
        Assert.Contains(manifest, line => line.Contains("\tvariant\t") && line.EndsWith("\twrite_xer_ctr_statefree", StringComparison.Ordinal));
        Assert.Contains(manifest, line => line.Contains("\tvariant\t") && line.EndsWith("_gqr_impl_true", StringComparison.Ordinal));
        Assert.Contains(manifest, line => line.Contains("\tvariant\t") && line.EndsWith("_gqr_impl_false", StringComparison.Ordinal));
        var rows = manifest.Skip(1).Select(row => row.Split('\t')).Where(row => row[1] == "function").ToArray();
        var baseRows = rows.Where(row => row[0] is "base" or "shared").ToArray();
        Assert.Equal(metadata.Count, baseRows.Length);
        foreach (var shard in baseRows.GroupBy(row => row[2]))
        {
            var code = File.ReadAllText(Path.Combine(shards, shard.Key));
            var symbols = Regex.Matches(code, @"(?m)^MKW_TRANSLATED_ENTRY\((\w+)\)").Select(m => m.Groups[1].Value);
            Assert.Equal(symbols, shard.Select(row => row[3]));
        }
    }
}
