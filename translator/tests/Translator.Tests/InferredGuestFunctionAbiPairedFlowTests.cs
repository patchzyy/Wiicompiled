using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Representation;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class InferredGuestFunctionAbiPairedFlowTests
{
    private const uint Function = MemoryLayout.RamBase;
    private const uint Callee = MemoryLayout.RamBase + 0x10;
    private const uint SaveFpr28 = 0x8002150c;
    private const uint RestoreFpr28 = 0x80021558;
    private const uint RestoreGpr27 = 0x800215ec;

    [Fact]
    public void ArgumentSurvivesJoinWithAnotherDefinition()
    {
        var abi = Infer(
            Block("entry", new IrBranch("eq", "replace", "join")),
            Block("replace", new IrLoad("f1", new IrAddress("r3", 0), 4), new IrJump("join")),
            Block("join", Add("f0", "f1", "f2"), new IrReturn(null)));

        Assert.Equal("f1,f2", ScalarArguments(abi));
    }

    [Fact]
    public void EntryLoopMergesAliasesFromItsBackedge()
    {
        var abi = Infer(
            Block("entry", Store("f4"), new IrBranch("eq", "body", "exit")),
            Block("body", Move("f4", "f2"), new IrJump("entry")),
            Block("exit", new IrReturn(null)));

        Assert.Equal("f2,f4", ScalarArguments(abi));
    }

    [Fact]
    public void EntryLoopCannotAssumeItsFirstPassIsPaired()
    {
        var abi = Infer(
            Block("entry", new IrBranch("eq", "body", "exit")),
            Block("body", Paired("f1", "PPC_PsNeg", "f1"), new IrJump("entry")),
            Block("exit", new IrReturn(null)));

        Assert.True(abi.WritesFloatReturnRegister);
        Assert.False(abi.ReturnsPairedScalarFloat);
    }

    [Theory]
    [InlineData("f2", false)]
    [InlineData("f3", true)]
    public void CallUnpacksOnlyItsScalarArguments(string returned, bool paired)
    {
        var provider = CreateProvider(new()
        {
            [Function] =
            [
                Block("entry",
                    Paired("f2", "PPC_PsNeg", "f4"),
                    Paired("f3", "PPC_PsNeg", "f4"),
                    Call(Callee, "f1", "f2", "f3"),
                    Move("f1", returned),
                    new IrReturn(null))
            ],
            [Callee] = [Block("entry", Add("f0", "f2", "f2"), new IrReturn(null))]
        });

        var abi = Get(provider, Function);
        Assert.True(abi.WritesFloatReturnRegister);
        Assert.Equal(paired, abi.ReturnsPairedScalarFloat);
    }

    [Theory]
    [InlineData(RestoreFpr28)]
    [InlineData(RestoreGpr27)]
    public void RestoreThunkKeepsPairedReturn(uint thunk)
    {
        var abi = Infer(Block("entry",
            Paired("f1", "PPC_PsSum0", "f4", "f5", "f6"),
            Call(thunk),
            new IrLoad("r0", new IrAddress("r1", 4), 4),
            new IrReturn(null)));

        Assert.True(abi.WritesFloatReturnRegister);
        Assert.True(abi.ReturnsPairedScalarFloat);
    }

    [Fact]
    public void SaveThunkKeepsFirstArgument()
    {
        var abi = Infer(Block("entry", Call(SaveFpr28, "f1"), Add("f0", "f1", "f1"), new IrReturn(null)));

        Assert.Equal("f1", ScalarArguments(abi));
    }

    [Fact]
    public void RestoreThunkReplacesOnlyTheRegistersItLoads()
    {
        var abi = Infer(Block("entry",
            Move("f27", "f1"),
            Move("f28", "f2"),
            Call(RestoreFpr28),
            Store("f27"),
            Store("f28"),
            new IrReturn(null)));

        Assert.Equal("f1", ScalarArguments(abi));
    }

    [Fact]
    public void PairedMoveKeepsIncomingPayload()
    {
        var abi = Infer(Block("entry",
            Paired("f2", "PPC_PsMr", "f1"),
            Add("f0", "f2", "f2"),
            new IrReturn(null)));

        Assert.Equal("", ScalarArguments(abi));
    }

    private static GuestFunctionAbi Infer(params IrBasicBlock[] blocks) =>
        Get(CreateProvider(new() { [Function] = blocks }), Function);

    private static GuestFunctionAbi Get(InferredGuestFunctionAbiProvider provider, uint address)
    {
        Assert.True(provider.TryGetGuestFunctionAbi($"func_{address:X8}", out var abi));
        return abi;
    }

    private static InferredGuestFunctionAbiProvider CreateProvider(Dictionary<uint, IrBasicBlock[]> functions)
    {
        var range = AddressRange.FromStartAndSize(MemoryLayout.RamBase, 0x20);
        var image = new ProgramImage(new byte[0x20], range, range, default, "abi-paired-flow");
        var canonical = new CanonicalIrStore();
        foreach (var (address, blocks) in functions)
        {
            var function = new IrFunction($"func_{address:X8}", "entry", blocks);
            canonical.Put(address, new SsaTransformer().Convert(function).Function);
        }
        return new InferredGuestFunctionAbiProvider(image, canonical);
    }

    private static string ScalarArguments(GuestFunctionAbi abi) =>
        string.Join(",", abi.ScalarFloatArgumentRegisters.Order(StringComparer.Ordinal));

    private static IrBasicBlock Block(string label, params IrInstruction[] instructions) => new(label, instructions);

    private static IrBinary Add(string destination, string left, string right) =>
        new(destination, IrValue.Register(left), IrValue.Register(right), "add");

    private static IrAssign Move(string destination, string source) => new(destination, IrValue.Register(source));

    private static IrStore Store(string source) => new(new IrAddress("r3", 0), IrValue.Register(source), 4);

    private static IrCall Paired(string destination, string target, params string[] arguments) =>
        new(destination, target, arguments.Select(IrValue.Register).ToArray());

    private static IrCall Call(uint target, params string[] arguments) =>
        new(string.Empty, $"func_{target:X8}", arguments.Select(IrValue.Register).ToArray());
}
