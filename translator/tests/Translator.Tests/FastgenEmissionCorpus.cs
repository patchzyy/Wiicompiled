using System.Text;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Build;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Representation;
using Translator.Core.Translation;

namespace Translator.Tests;

internal static class FastgenEmissionCorpus
{
    public static IEnumerable<(uint Address, string Code)> Emit(FunctionTranslator translator)
    {
        const uint pc = 0x80520000;
        var function = new IrFunction($"func_{pc:X8}", "entry", [new IrBasicBlock("entry",
        [
            new IrAssign("wide_signed_0", IrValue.Register("r4")),
            new IrResolveGuestMemoryRange("guest_range_0", IrValue.Register("r3"), 0, 8, true, false),
            new IrResolvedLoad("wide_unsigned_0", "guest_range_0", new IrAddress("r3", 0), 0, 8),
            new IrAssign("rounded_0", IrValue.Register("f1")),
            new IrAssign("r5", IrValue.Register("wide_signed_0")),
            new IrAssign("r7", IrValue.Register("wide_unsigned_0")),
            new IrAssign("f2", IrValue.Register("rounded_0")),
            new IrReturn(null)
        ])]);
        // the range pass runs after SSA renaming. its load and consumer must use the same local.
        var ssa = new SsaResult(function, IrCfg.Build(function));
        var types = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
        {
            ["wide_signed"] = ValueRepresentation.Int64,
            ["wide_unsigned"] = ValueRepresentation.UInt64,
            ["rounded"] = ValueRepresentation.Float32
        });
        var signature = new FunctionAbiClassification(function.Name, ValueRepresentation.Void);
        var generator = new CxxLinearCodeGenerator();
        var code = generator.EmitWithFacts(pc, ssa, signature, types).Code;
        Assert.Contains("    int64_t wide_signed_0 = 0;", code);
        Assert.Contains("    uint64_t wide_unsigned_0 = 0;", code);
        Assert.Contains("    float rounded_0 = 0.0f;", code);
        Assert.Contains("wide_unsigned_0 = MemoryInline::ReadResolved64(guest_range_0, 0u, r3);", code);
        Assert.Contains("r7 = wide_unsigned_0;", code);
        yield return (pc, code);

        // void has a public formatting contract but can never be a local.
        Assert.Equal("void", RepresentationFormatter.ToCxx(ValueRepresentation.Void));
        Assert.Empty(RepresentationFormatter.DefaultValue(ValueRepresentation.Void));
        var invalid = new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>
            { ["wide_signed"] = ValueRepresentation.Void });
        var error = Assert.Throws<InvalidOperationException>(() => generator.EmitWithFacts(pc, ssa, signature, invalid));
        Assert.Contains("void local wide_signed", error.Message);

        const uint target = pc + 0x200;
        var name = $"func_{target:X8}";
        var branch = new IrFunction(name, "entry", [
            new IrBasicBlock("entry", [new IrBranch("raw", "taken", "next", "((true) && ((GetCRBit(ctx, 0, 2) == true)))")]),
            new IrBasicBlock("next", [new IrAssign("r3", IrValue.Imm(2)), new IrReturn(null)]),
            new IrBasicBlock("taken", [new IrAssign("r3", IrValue.Imm(7)), new IrReturn(null)])
        ]);
        var leaf = new SsaTransformer().Convert(branch).Function;
        var contract = CxxLinearCodeGenerator.WithLeafCallFacts(leaf, GuestAbiContractAnalyzer.Analyze(leaf));
        var contracts = new Dictionary<uint, GuestAbiContract> { [target] = contract };
        var options = new TranslationOptions(EnableLeafInlining: false, GuestAbiContracts: contracts,
            StateFreeAbiContracts: contracts, StateFreeCallSymbols: new Dictionary<uint, string> { [target] = name + "_statefree" });
        var result = translator.LowerCanonical(target, leaf, options with { EmitStateFreeLeafVariant = true });
        Assert.Contains("GetCRBitResident(cached_cr,", result.CxxCode);
        yield return (target, result.CxxCode);
        contracts[target] = Assert.IsType<GuestStateFreeEmissionFacts>(result.Emission?.StateFree).Contract;
        var caller = new IrFunction($"func_{target + 64:X8}", "entry",
            [new IrBasicBlock("entry", [new IrCall("", name, []), new IrReturn(null)])]);
        var call = translator.LowerCanonical(target + 64, new SsaTransformer().Convert(caller).Function, options);
        Assert.Contains($" = {name}_statefree(", call.CxxCode);
        yield return (target + 64, call.CxxCode);
    }

    // old inputs have only a public entry. keep this independent shard set out of the main body manifest.
    public static void CheckPublicRegistration(string root, TranslatedBuildShardOptions options)
    {
        const uint address = 0x80520400;
        const string symbol = "func_80520400";
        var source = CxxLinearCodeGenerator.PublicFunctionDefinitionSignature(symbol) + " {}\n" +
            GeneratedMarkers.BaseRegistration(address, symbol, true, 0) + "\n";
        var bytes = Encoding.UTF8.GetBytes(source);
        var entry = new BaseTranslationFunctionMetadata(symbol + ".cpp", bytes.Length,
            ChecksumUtilities.Sha256Hex(bytes), address, []);
        var directory = Directory.CreateDirectory(Path.Combine(root, "public_entry")).FullName;
        File.WriteAllBytes(Path.Combine(directory, entry.RelativePath), bytes);
        var metadata = Path.Combine(directory, "base_output.json");
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadata,
            BaseTranslationOutputMetadata.Create([entry], TranslationQualityMetadata.Clean, "public"));
        var output = Path.Combine(directory, "shards");
        TranslatedBuildShardEmitter.Emit(options with
        {
            BaseMetadataPath = metadata, BaseFunctionsDirectory = directory, OutputDirectory = output,
            BaseShardCount = 1, RegistrationShardCount = 1
        });
        foreach (var kind in new[] { "registration", "dispatch" })
        {
            var row = File.ReadLines(Path.Combine(output, "fastgen.tsv")).Select(line => line.Split('\t'))
                .Single(parts => parts[0] == "base" && parts[1] == kind);
            var text = File.ReadAllText(Path.Combine(output, row[2]));
            Assert.Contains("&" + symbol + ",", text);
            Assert.DoesNotContain("MKW_TRANSLATED_BODY_POINTER(" + symbol + ")", text);
            Assert.DoesNotContain("MKW_DECLARE_TRANSLATED_BODY(" + symbol + ")", text);
        }
    }
}
