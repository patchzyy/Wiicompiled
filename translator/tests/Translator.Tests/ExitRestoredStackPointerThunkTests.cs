using System;
using System.Collections.Generic;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

[CollectionDefinition(nameof(GuestSaveRestoreThunkOverride), DisableParallelization = true)]
public sealed class GuestSaveRestoreThunkOverride
{
}

/// <summary>
/// The no-op r1 write-back proof sees only IR definitions of r1. An inline restore thunk whose range
/// starts at or below r1 loads r1 from the frame without one, so it keeps the write-back. These
/// tests swap the process-wide thunk ranges, so they run alone.
/// </summary>
[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class ExitRestoredStackPointerThunkTests
{
    private const uint RestGprBase = 0x80030000u;

    private static string Emit(IrFunction function) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            guestAbiContracts: new Dictionary<uint, GuestAbiContract>());

    private static IrFunction RestoreThrough(string name, int startRegister) =>
        new(name, "entry", new[]
        {
            new IrBasicBlock("entry", new IrInstruction[]
            {
                new IrBinary("r11", IrValue.Register("r1"), IrValue.Imm(128), "add"),
                new IrCall(string.Empty, $"0x{RestGprBase + (uint)(startRegister - 1) * 4:X8}", Array.Empty<IrValue>()),
                new IrReturn(null)
            })
        });

    [Fact]
    public void CompactCallsCarryTheInlineThunksFrameBaseAndRegisterWindow()
    {
        var previous = GuestSaveRestoreThunks.Current;
        GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.FromFunctionMap(FunctionMap.Parse(
            ["80030000 _save_gpr_30", "80030004 _save_gpr_31",
             "80030100 _rest_gpr_30", "80030104 _rest_gpr_31"],
            "compact-gpr-thunks"));
        try
        {
            foreach (var save in new[] { true, false })
            {
                var function = new IrFunction("compact_thunk", "entry",
                [
                    new IrBasicBlock("entry",
                    [
                        new IrCall("lr", save ? "0x80030000" : "0x80030100", []),
                        new IrReturn(null)
                    ])
                ]);
                var contract = GuestAbiContractAnalyzer.Analyze(function);
                var expected = (1u << 11) | (save ? 3u << 30 : 0u);
                Assert.Equal(expected, contract.GprReadBeforeWriteMask);
                var live = GuestStateLivenessAnalyzer.Analyze(function, new Dictionary<uint, GuestAbiContract>(),
                    GuestStateLivenessAnalyzer.MaterializedContextExit(contract));
                Assert.Equal(expected, live.BlockLiveIn["entry"].Gpr);
                var code = new CxxLinearCodeGenerator().Emit(
                    0x80001000u, new SsaTransformer().Convert(function),
                    new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
                    new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
                    emitStateFreeLeafVariant: true,
                    stateFreeCallSymbols: new Dictionary<uint, string> { [0x80001000u] = "thunk_native" });
                Assert.Contains("uint32_t cached_r11 = native_r11;", code, StringComparison.Ordinal);
                if (save)
                    Assert.Contains("uint32_t cached_r31 = native_r31;", code, StringComparison.Ordinal);
            }
        }
        finally
        {
            GuestSaveRestoreThunks.Current = previous;
        }
    }

    [Fact]
    public void RestoreThunkCoveringTheStackPointerKeepsItsWriteBack()
    {
        var previous = GuestSaveRestoreThunks.Current;
        GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.FromFunctionMap(FunctionMap.Parse(
            [$"{RestGprBase:x8} _rest_gpr_1", $"{RestGprBase + 30 * 4:x8} _rest_gpr_31"],
            "rest-gpr-from-r1"));
        try
        {
            var throughR1 = Emit(RestoreThrough("restores_r1", 1));
            Assert.Contains("r1 = MemoryInline::", throughR1, StringComparison.Ordinal);
            Assert.Contains("ctx->gpr[1] = r1;", throughR1, StringComparison.Ordinal);

            // A restore from r14 up leaves r1 alone, so its exit still skips the no-op write-back.
            var fromR14 = Emit(RestoreThrough("restores_from_r14", 14));
            Assert.Contains("r14 = MemoryInline::", fromR14, StringComparison.Ordinal);
            Assert.DoesNotContain("ctx->gpr[1] = r1;", fromR14, StringComparison.Ordinal);
        }
        finally
        {
            GuestSaveRestoreThunks.Current = previous;
        }
    }
}
