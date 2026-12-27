using Translator.Core.Analysis;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class LinkedAddressRemapTests
{
    private const uint LinkBase = 0x803992E0u;
    private const uint GuestBase = 0x81800000u;

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void GuestCallInvalidatesVolatileBasesAndKeepsNonvolatileBases(bool indirect)
    {
        IrInstruction call = indirect
            ? new IrIndirectCall(string.Empty, IrValue.Register("ctr"), Array.Empty<IrValue>())
            : new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>());
        var code = Emit(
            AddressConstant("r31"),
            AddressConstant("r3"),
            call,
            new IrLoad("r5", new IrAddress("r3", 8), 4),
            new IrLoad("r6", new IrAddress("r31", 12), 4),
            new IrReturn(null));

        Assert.Contains("FlatRead32D<8>(r3)", code, StringComparison.Ordinal);
        Assert.DoesNotContain($"0x{GuestBase + 0x18:X8}u", code, StringComparison.Ordinal);
        Assert.Contains($"FlatRead32(0x{GuestBase + 0x1C:X8}u)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void GuestCallAlsoInvalidatesAnUnchangedSsaName()
    {
        var function = Function(
            AddressConstant("r3_1"),
            new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
            new IrLoad("r5_1", new IrAddress("r3_1", 8), 4),
            new IrReturn(null));

        var code = Emit(new SsaResult(function, IrCfg.Build(function)));

        Assert.Contains("FlatRead32D<8>(r3)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void StringLoadInvalidatesOnlyTheRegistersItWrites()
    {
        var code = Emit(
            AddressConstant("r3"),
            AddressConstant("r4"),
            new IrCall(string.Empty, "PPC_Lswi",
                new[] { IrValue.Imm(3), IrValue.Register("r7"), IrValue.Imm(4) }),
            new IrLoad("r5", new IrAddress("r3", 8), 4),
            new IrLoad("r6", new IrAddress("r4", 12), 4),
            new IrReturn(null));

        Assert.Contains("FlatRead32D<8>(r3)", code, StringComparison.Ordinal);
        Assert.Contains($"FlatRead32(0x{GuestBase + 0x1C:X8}u)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void RestoreThunkInvalidatesTheRestoredRegisters()
    {
        var restore = Assert.IsType<GuestSaveRestoreThunkRange>(GuestSaveRestoreThunks.Current.RestGpr);
        var code = Emit(
            AddressConstant("r31"),
            AddressConstant("r3"),
            new IrCall(string.Empty, $"0x{restore.BaseAddress:X8}", Array.Empty<IrValue>()),
            new IrLoad("r5", new IrAddress("r31", 8), 4),
            new IrLoad("r6", new IrAddress("r3", 12), 4),
            new IrReturn(null));

        Assert.Contains("FlatRead32D<8>(r31)", code, StringComparison.Ordinal);
        Assert.Contains($"FlatRead32(0x{GuestBase + 0x1C:X8}u)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ResolvedLoadsInvalidateTheirDestinations()
    {
        var instructions = new List<IrInstruction> { AddressConstant("r3"), AddressConstant("r4") };
        for (var i = 0; i < 8; i++)
            instructions.Add(new IrLoad($"r{3 + i}", new IrAddress("r12", i * 4), 4));
        instructions.Add(new IrLoad("r5", new IrAddress("r3", 8), 4));
        instructions.Add(new IrLoad("r6", new IrAddress("r4", 12), 4));
        instructions.Add(new IrReturn(null));

        var code = Emit(instructions.ToArray());

        Assert.Contains("ReadResolvedPair32(", code, StringComparison.Ordinal);
        Assert.Contains("FlatRead32D<8>(r3)", code, StringComparison.Ordinal);
        Assert.Contains("FlatRead32D<12>(r4)", code, StringComparison.Ordinal);
    }

    private static IrAssign AddressConstant(string register) =>
        new(register, IrValue.Imm(unchecked((int)(LinkBase + 0x10))));

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("linked_load", "entry", new[] { new IrBasicBlock("entry", instructions) });

    private static string Emit(params IrInstruction[] instructions) =>
        Emit(new SsaTransformer().Convert(Function(instructions)));

    private static string Emit(SsaResult ssa) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u, ssa,
            new FunctionAbiClassification(ssa.Function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            moduleLinkBase: LinkBase,
            moduleGuestBase: GuestBase,
            moduleLinkedCodeSize: 0x1000);
}
