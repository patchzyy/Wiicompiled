using Translator.Core.Analysis;
using Translator.Core.Ir;
using Xunit;

namespace Translator.Tests;

public sealed class HardwareReachTests
{
    private const uint Entry = 0x80004000;
    private const uint Middle = 0x80005000;
    private const uint Driver = 0x80006000;
    private const uint Pointed = 0x80007000;

    private static IrFunction Function(params IrInstruction[] instructions) =>
        new("test", "entry", [new IrBasicBlock("entry", [.. instructions, new IrReturn(null)])]);

    private static IrInstruction Call(uint address) => new IrCall(string.Empty, $"0x{address:X8}", []);
    private static IrInstruction Const(string register, uint value) => new IrAssign(register, IrValue.Imm(value));
    private static IrInstruction Read(string register, int offset, int size = 4) =>
        new IrLoad("r9", new IrAddress(register, offset), size);
    private static IrInstruction Write(string register, int offset, int size = 4) =>
        new IrStore(new IrAddress(register, offset), IrValue.Register("r8"), size);

    private static IReadOnlyList<HardwareFinding> Find(Dictionary<uint, IrFunction> functions,
        uint[]? natives = null, uint[]? pointers = null, Func<uint, bool>? isEntry = null) =>
        HardwareReach.Find(functions,
            functions.ToDictionary(pair => pair.Key, pair => GuestAbiContractAnalyzer.Analyze(pair.Value)),
            Entry, pointers ?? [], (natives ?? []).Contains, isEntry ?? (_ => true));

    private static Dictionary<uint, IrFunction> Chain() => new()
    {
        [Entry] = Function(Call(Middle)),
        [Middle] = Function(Call(Driver)),
        [Driver] = Function(Const("r3", 0xCD006800), Read("r3", 0x14), Write("r3", 0))
    };

    [Fact]
    public void ReportsTheRegistersAndHowTheGameGetsThere()
    {
        var finding = Assert.Single(Find(Chain()));
        Assert.Equal(Driver, finding.Function);
        Assert.Equal([new HardwareAccess(0xCD006814, 4, false), new HardwareAccess(0xCD006800, 4, true)], finding.Accesses);
        Assert.Equal([Entry, Middle, Driver], finding.Path);
    }

    [Theory]
    [InlineData(Middle)]
    [InlineData(Driver)]
    public void ANativeReplacesEverythingBelowIt(uint native) => Assert.Empty(Find(Chain(), [native]));

    [Fact]
    public void AnotherWayAroundTheNativeStillCounts()
    {
        var functions = Chain();
        functions[Entry] = Function(Call(Middle), Call(Pointed));
        functions[Pointed] = Function(Call(Driver));
        Assert.Equal([Entry, Pointed, Driver], Assert.Single(Find(functions, [Middle])).Path);
    }

    [Fact]
    public void OnlyFunctionPointersCanStartCode()
    {
        var functions = Chain();
        functions[Entry] = Function();
        Assert.Empty(Find(functions));
        Assert.Equal([Driver], Assert.Single(Find(functions, pointers: [Driver])).Path);
        Assert.Empty(Find(functions, pointers: [Driver], isEntry: address => address != Driver));

        // a pointer formed in code counts too
        functions[Entry] = Function(Const("r3", Driver));
        Assert.Equal([Entry, Driver], Assert.Single(Find(functions)).Path);
        Assert.Empty(Find(functions, isEntry: address => address != Driver));
    }

    [Fact]
    public void SwitchCasesOfANativeAreReplacedWithIt()
    {
        var functions = Chain();
        functions[Entry] = Function();
        functions[Middle] = new IrFunction("test", "entry", [new IrBasicBlock("entry",
            [new IrJumpTable("r3", [new IrJumpTableCase(Driver, "case")])])]);
        Assert.Single(Find(functions, pointers: [Driver]));
        Assert.Empty(Find(functions, [Middle], [Driver]));
    }

    [Theory]
    [InlineData(0xCC008000u, 0, false)]  // graphics commands
    [InlineData(0xCC010000u, -0x8000, false)]
    [InlineData(0xCCCCCCCDu, 0, false)]  // what compilers multiply with to divide by ten
    [InlineData(0xCC003000u, 0, true)]
    [InlineData(0xCD8000C0u, 0, true)]
    public void OnlyDeviceRegistersCount(uint value, int offset, bool reported)
    {
        var constant = new Dictionary<uint, IrFunction> { [Entry] = Function(Const("r3", value), Write("r3", offset)) };
        if (value != 0xCCCCCCCDu) Assert.Equal(reported, Find(constant).Count != 0);

        var indexed = new Dictionary<uint, IrFunction>
        {
            [Entry] = Function(Const("r3", value), new IrBinary("r4", IrValue.Register("r3"), IrValue.Register("r5"), "add"),
                Write("r4", offset))
        };
        Assert.Equal(reported, Find(indexed).Count != 0);
    }

    [Theory]
    [InlineData(0xCC00206Eu, 2, false, true)]
    [InlineData(0xCC00206Eu, 2, true, false)]
    [InlineData(0xCC00206Cu, 4, false, false)]
    [InlineData(0xCC00500Au, 2, false, true)]
    [InlineData(0xCC00500Au, 2, true, true)]
    [InlineData(0xCD0000C0u, 4, false, true)]
    [InlineData(0xCD0000C0u, 4, true, true)]
    [InlineData(0xCD0000C4u, 4, true, false)]
    public void InlinedHelpersWithANativeAreNotReported(uint address, int size, bool write, bool replaced)
    {
        var functions = new Dictionary<uint, IrFunction>
        {
            [Entry] = Function(Const("r3", address & 0xFFFF0000), write ? Write("r3", (int)(address & 0xFFFF), size)
                : Read("r3", (int)(address & 0xFFFF), size))
        };
        Assert.Equal(replaced, Find(functions).Count == 0);
    }
}
