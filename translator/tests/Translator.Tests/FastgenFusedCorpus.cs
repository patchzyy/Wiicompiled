using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

internal static class FastgenFusedCorpus
{
    private const uint Return = 0x4E800020;
    private static readonly TranslationOptions Standard = new(EnableLeafInlining: false);

    public static IEnumerable<(uint Address, uint[] Words, TranslationOptions Options)> Programs()
    {
        // cmpw / cmplw followed by blt, bge, bgt or ble. both exits expose cr0 and the branch decision.
        var address = 0x80400000u;
        foreach (uint compare in new uint[] { 0x7C032000, 0x7C032040 })
        foreach (uint branch in new uint[] { 0x4180000C, 0x4080000C, 0x4181000C, 0x4081000C })
        {
            yield return (address, [compare, branch, 0x38A00000, Return, 0x38A00001, Return], Standard);
            address += 0x40;
        }

        var linked = Standard with
        {
            ModuleLinkBase = 0x80500000, ModuleGuestBase = 0x80600000, ModuleLinkedCodeSize = 0x100
        };
        // lis r4,0x8050 and lwz r5,8(r4)
        yield return (0x80401000, [0x3C808050, 0x80A40008, Return], linked);

        // the second callee advances lr past lis, so the load must keep the incoming 0x80700008.
        foreach (var skip in new[] { false, true })
        {
            var caller = skip ? 0x80401200u : 0x80401100u;
            var callee = caller + 0x40;
            yield return (caller,
                [0x7CC802A6, 0x3C808070, 0x48000039, 0x3C808050, 0x80A40008, 0x7CC803A6, Return],
                linked with { LrContinuationCallTargets = new HashSet<uint> { callee } });
            uint[] body = skip ? [0x7CE802A6, 0x38E70004, 0x7CE803A6, Return] : [Return];
            yield return (callee, body, Standard);
        }
    }

    public static IEnumerable<(uint Address, string Code)> ExtraFunctions()
    {
        // fcmpo and fcmpu lift to IrSetCrField. exercise the helper form at the canonical ir boundary.
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage());
        var address = 0x804F0000u;
        foreach (var field in new[] { IrValue.Imm(5), IrValue.Register("r3") })
        {
            var function = new IrFunction($"func_{address:X8}", "entry",
            [
                new IrBasicBlock("entry",
                [
                    new IrCall(string.Empty, "PPC_Fcmp", [field, IrValue.Register("f1"), IrValue.Register("f2")]),
                    new IrReturn(null)
                ])
            ]);
            var ssa = new SsaTransformer().Convert(function);
            var result = translator.LowerCanonical(address, ssa.Function, Standard);
            Assert.Equal(0, result.Metrics.UnsupportedInstructionCount);
            var selector = field.Constant.HasValue ? "5" : "static_cast<uint32_t>(r3) & 7u";
            Assert.Contains($"SetCRFloatResident(cr, {selector}, f1.d, f2.d);", result.CxxCode);
            yield return (address, result.CxxCode);
            address += 0x40;
        }
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenFusedCorpusTests
{
    [Fact]
    public void ComparisonsMaterializeBothEdgesAndOnlyResumableLoadsCheckTheBase()
    {
        var programs = FastgenFusedCorpus.Programs().ToArray();
        var image = TranslatorCppTestHarness.CreateImage(programs.SelectMany(p =>
            p.Words.Select((word, i) => (p.Address + 4 * (uint)i, word))).ToArray());
        var translator = new FunctionTranslator(image, guardCode: true);
        var entries = programs.Select(p => p.Address).ToHashSet();
        foreach (var (address, words, options) in programs)
        {
            var code = translator.Translate(address, options with { KnownFunctionEntryPoints = entries }).CxxCode;
            if (options.ModuleLinkBase.HasValue)
            {
                if (options.LrContinuationCallTargets is null)
                    Assert.Contains("FlatRead32(0x80600008u)", code);
                else
                {
                    Assert.Contains($"case 0x{address + 16:X8}u:", code);
                    Assert.Contains("== 0x80500008u ? 0x80600008u : static_cast<uint32_t>((r4 + 8))", code);
                }
            }
            else if (words[0] is 0x7C032000 or 0x7C032040)
            {
                var cast = words[0] == 0x7C032000 ? "int32_t" : "uint32_t";
                var less = words[1] is 0x4180000C or 0x4080000C;
                var (fixedValue, other, alternate) = less ? ("8u", ">", "4u") : ("4u", "<", "8u");
                var fixedEdge = $"SetCRResident(cr, xer, 0, {fixedValue});";
                var test = $"static_cast<{cast}>(r3) {other} static_cast<{cast}>(r4)";
                var splitEdge = $"SetCRResident(cr, xer, 0, {test} ? {alternate} : 2u);";
                Assert.Contains(fixedEdge, code);
                Assert.Contains(splitEdge, code);
                var branchOnSet = words[1] is 0x4180000C or 0x4181000C;
                Assert.Equal(branchOnSet, code.IndexOf(fixedEdge, StringComparison.Ordinal) <
                                          code.IndexOf(splitEdge, StringComparison.Ordinal));
            }
        }
    }
}
