using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class PollLoopsTests
{
    private const uint Entry = 0x80004000;
    private const uint Callee = 0x80004100;
    private const uint SecondCallee = 0x80004200;
    private const uint DisableInterrupts = 0x80004300;
    private const uint RestoreInterrupts = 0x80004400;
    private const uint WakeupThread = 0x80004500;
    private const uint ReadDrawSync = 0x80004600;

    private static readonly uint[] LeafLoop =
    [
        0x3C808040, // lis r4, 0x8040
        0x80040000, // loop: lwz r0, 0(r4)
        0x2C000000, // cmpwi r0, 0
        0x4182FFF8, // beq loop
        0x4E800020  // blr
    ];

    // while (flag == 0) callee(); (*pointer)();
    private static readonly uint[] CallingLoop =
    [
        0x9421FFF0, // stwu r1, -16(r1)
        0x7C0802A6, // mflr r0
        0x90010014, // stw r0, 20(r1)
        0x48000008, // b check
        0x480000F1, // loop: bl Callee
        0x3C808040, // check: lis r4, 0x8040
        0x80040000, // lwz r0, 0(r4)
        0x2C000000, // cmpwi r0, 0
        0x4182FFF0, // beq loop
        0x81840008, // lwz r12, 8(r4)
        0x7D8903A6, // mtctr r12
        0x4E800421, // bctrl
        0x80010014, // lwz r0, 20(r1)
        0x7C0803A6, // mtlr r0
        0x38210010, // addi r1, r1, 16
        0x4E800020  // blr
    ];

    [Fact]
    public void FlagLoopIsServicedOnItsBackEdge()
    {
        var function = Service(out var count, (Entry, LeafLoop));

        Assert.Equal(1, count);
        var service = Assert.Single(function!.Blocks, static block => block.Instructions.Any(IsService));
        Assert.Equal(1, Mode(function));
        var jump = Assert.IsType<IrJump>(service.Instructions[^1]);
        Assert.Contains(function.Blocks.Single(block => block.Label == jump.TargetLabel).Instructions, static i => i is IrLoad);
        Validate(function);
    }

    [Fact]
    public void ServiceCallReachesTheGeneratedCode()
    {
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(Words((Entry, LeafLoop))));
        var function = Service(out _, (Entry, LeafLoop));

        Assert.Contains(PollLoops.ServiceHelper + "(", translator.LowerCanonical(Entry, function!, Options).CxxCode);
    }

    [Fact]
    public void RepeatedWakeupOfTheSameQueueServicesInterrupts()
    {
        var function = Service(out var count, (Entry,
        [
            0x9421FFF0, // stwu r1, -16(r1)
            0x7C0802A6, // mflr r0
            0x90010014, // stw r0, 20(r1)
            0x386DFFE0, // loop: addi r3, r13, -32
            0x480004F1, // bl OSWakeupThread
            0x4BFFFFF8  // b loop
        ]));

        Assert.Equal(1, count);
        Assert.Equal(1, Mode(function!));
        Validate(function!);
    }

    [Fact]
    public void LoopMayCallAnEmptyFunction()
    {
        var function = Service(out var count, (Entry, CallingLoop), (Callee, [0x4E800020]));

        Assert.Equal(1, count);
        Assert.Equal(1, Mode(function!));
        Validate(function!);
    }

    // while (flag == 0) { if (work()) continue; other = 1; }
    private static uint[] WorkerLoop(uint store = 0x901E0004, uint test = 0x801E0000) =>
    [
        0x9421FFF0, // stwu r1, -16(r1)
        0x7C0802A6, // mflr r0
        0x90010014, // stw r0, 20(r1)
        0x3FC08040, // lis r30, 0x8040
        0x48000018, // b check
        0x480000ED, // loop: bl Callee
        0x2C030000, // cmpwi r3, 0
        0x4182000C, // beq check
        0x38000001, // li r0, 1
        store,      // stw r0, 4(r30)
        test,       // check: lwz r0, 0(r30)
        0x7C000034, // cntlzw r0, r0
        0x5400D97F, // rlwinm. r0, r0, 27, 5, 31
        0x4082FFE0, // bne loop
        0x80010014, // lwz r0, 20(r1)
        0x7C0803A6, // mtlr r0
        0x38210010, // addi r1, r1, 16
        0x4E800020  // blr
    ];

    private static readonly uint[] StoringCallee = [0x3C808040, 0x90640008, 0x4E800020];

    [Fact]
    public void WorkerThatRunsUntilAFlagChangesIsServicedOnEveryBackEdge()
    {
        var function = Service(out var count, (Entry, WorkerLoop()), (Callee, StoringCallee));

        Assert.Equal(2, count);
        // it does work, so it may not sleep
        Assert.All(function!.Blocks.SelectMany(static block => block.Instructions).Where(IsService),
            static service => Assert.Equal(0, ((IrCall)service).Arguments[0].Constant));
        Validate(function);
    }

    [Theory]
    [InlineData(0x901E0000u, 0x801E0000u)] // writes the flag itself
    [InlineData(0x901E0004u, 0x80010008u)] // the flag is a local variable
    [InlineData(0x901E0004u, 0x7C601B78u)] // tests what the callee returned
    [InlineData(0x901E0004u, 0x841E0004u)] // walks an array
    public void WorkerThatMayEndItselfIsLeftAlone(uint store, uint test)
    {
        Assert.Null(Service(out var count, (Entry, WorkerLoop(store, test)), (Callee, StoringCallee)));
        Assert.Equal(0, count);
    }

    [Fact]
    public void WorkerThatTestsAReturnedFloatIsLeftAlone()
    {
        Assert.Null(Service(out var count, (Entry,
        [
            0x9421FFF0, // stwu r1, -16(r1)
            0x7C0802A6, // mflr r0
            0x90010014, // stw r0, 20(r1)
            0x3FC08040, // lis r30, 0x8040
            0x480000F1, // loop: bl Callee
            0xC01E0000, // lfs f0, 0(r30)
            0xFC010040, // fcmpo cr0, f1, f0
            0x4180FFF4, // blt loop
            0x80010014, // lwz r0, 20(r1)
            0x7C0803A6, // mtlr r0
            0x38210010, // addi r1, r1, 16
            0x4E800020  // blr
        ]), (Callee, StoringCallee)));
        Assert.Equal(0, count);
    }

    [Fact]
    public void LoopThatCallsAFunctionThatStoresMayNotIdle()
    {
        var function = Service(out _, (Entry, CallingLoop), (Callee,
        [
            0x3C808040, // lis r4, 0x8040
            0x90040004, // stw r0, 4(r4)
            0x4E800020  // blr
        ]));

        Assert.Equal(0, Mode(function!));
    }

    [Fact]
    public void LoopMayCallThroughATailCallThatMasksInterrupts()
    {
        var function = Service(out var count,
            (Entry,
            [
                0x9421FFF0, // stwu r1, -16(r1)
                0x7C0802A6, // mflr r0
                0x90010014, // stw r0, 20(r1)
                0x480000F5, // loop: bl Callee
                0x2C030003, // cmpwi r3, 3
                0x4082FFF8, // bne loop
                0x80010014, // lwz r0, 20(r1)
                0x7C0803A6, // mtlr r0
                0x38210010, // addi r1, r1, 16
                0x4E800020  // blr
            ]),
            (Callee, [0x48000100]), // b SecondCallee
            (SecondCallee,
            [
                0x9421FFF0, // stwu r1, -16(r1)
                0x7C0802A6, // mflr r0
                0x90010014, // stw r0, 20(r1)
                0x93E1000C, // stw r31, 12(r1)
                0x480000F1, // bl DisableInterrupts
                0x3C808040, // lis r4, 0x8040
                0x8BE40000, // lbz r31, 0(r4)
                0x480001E5, // bl RestoreInterrupts
                0x7FE3FB78, // mr r3, r31
                0x80010014, // lwz r0, 20(r1)
                0x83E1000C, // lwz r31, 12(r1)
                0x7C0803A6, // mtlr r0
                0x38210010, // addi r1, r1, 16
                0x4E800020  // blr
            ]));

        Assert.Equal(1, count);
        Assert.Equal(1, Mode(function!));
    }

    [Fact]
    public void LoopMayWriteAStackSlotItReadsBackInTheSameIteration()
    {
        Service(out var count, (Entry,
        [
            0x3C808040, // lis r4, 0x8040
            0x80040000, // loop: lwz r0, 0(r4)
            0x90010008, // stw r0, 8(r1)
            0x80010008, // lwz r0, 8(r1)
            0x2C000006, // cmpwi r0, 6
            0x4182FFF0, // beq loop
            0x4E800020  // blr
        ]));

        Assert.Equal(1, count);
    }

    // while (next == displayed) with next wrapped to zero on every pass
    [Fact]
    public void LoopThatResetsARegisterToAConstantMayNotIdle()
    {
        var function = Service(out var count, (Entry,
        [
            0x2C1E0003, // loop: cmpwi r30, 3
            0x4080000C, // bge reset
            0x2C1E0000, // cmpwi r30, 0
            0x40800008, // bge check
            0x3BC00000, // reset: li r30, 0
            0x3C808040, // check: lis r4, 0x8040
            0xA8640018, // lha r3, 24(r4)
            0x7C1E1800, // cmpw r30, r3
            0x4182FFE0, // beq loop
            0x4E800020  // blr
        ]));

        Assert.Equal(1, count);
        Assert.Equal(0, Mode(function!));
        Validate(function!);
    }

    [Fact]
    public void RetraceCountSpilledInTheHeaderCanBeReadAfterAnExitCheck()
    {
        var function = Service(out var count, (Entry,
        [
            0x9421FFE0, // stwu r1, -32(r1)
            0x480000FD, // loop: bl callee
            0x90610008, // stw r3, 8(r1)
            0x801F000C, // lwz r0, 12(r31)
            0x80610008, // lwz r3, 8(r1)
            0x7C030040, // cmplw r3, r0
            0x41800018, // blt done
            0x807F000C, // lwz r3, 12(r31)
            0x80010008, // lwz r0, 8(r1)
            0x7C030050, // subf r0, r3, r0
            0x7C00F040, // cmplw r0, r30
            0x4180FFD8, // blt loop
            0x38210020, // done: addi r1, r1, 32
            0x4E800020  // blr
        ]), (Callee, [0x4E800020]));

        Assert.Equal(1, count);
        Assert.Equal(1, Mode(function!));
        Validate(function!);
    }

    [Fact]
    public void CounterReadOnlyByCalleeIsStillCarried()
    {
        Assert.Null(Service(out _,
            (Entry,
            [
                0x9421FFF0, 0x7C0802A6, 0x90010014,
                0x3BE00064, // li r31, 100
                0x480000F1, // loop: bl callee
                0x7C7F1B78, // mr r31, r3
                0x2C1F0000, 0x4082FFF4,
                0x80010014, 0x7C0803A6, 0x38210010, 0x4E800020
            ]),
            (Callee, [0x387FFFFF, 0x4E800020]))); // addi r3, r31, -1
    }

    [Fact]
    public void CounterReloadedThroughStackAliasIsStillCarried()
    {
        Assert.Null(Service(out _, (Entry,
        [
            0x9421FFF0, 0x38810008, 0x38A00064, 0x90A10008,
            0x80C40000, // loop: lwz r6, 0(r4) where r4 is r1 + 8
            0x2C060000, 0x41820020, 0x38A6FFFF,
            0x90A10008, // stw r5, 8(r1)
            0x2C050000, 0x41820010, 0x80C10008, 0x2C060001,
            0x4082FFDC, 0x38210010, 0x4E800020
        ])));
    }

    [Theory]
    [InlineData(0x7C0C42E6u)] // mftb r0
    [InlineData(0x7C0C42A6u)] // mfspr r0, 268
    public void LoopThatReadsTheClockMayNotIdle(uint readClock)
    {
        var function = Service(out var count, (Entry,
        [
            0x3C808040, // lis r4, 0x8040
            0x80640000, // loop: lwz r3, 0(r4)
            readClock,
            0x7C001840, // cmplw r0, r3
            0x4180FFF4, // blt loop
            0x4E800020  // blr
        ]));

        Assert.Equal(1, count);
        Assert.Equal(0, Mode(function!));
    }

    // while (flag == 0) if (clock() >= limit) flag = 1;
    private static uint[] WaitWithTimeout(uint step, uint compare) =>
    [
        0x3FC08040, // lis r30, 0x8040
        0x48000020, // b check
        step,       // loop
        0x809E0004, // lwz r4, 4(r30)
        compare,
        0x41800010, // blt check
        0x38000001, // li r0, 1
        0x901E0000, // stw r0, 0(r30)
        0x60000000, // nop
        0x801E0000, // check: lwz r0, 0(r30)
        0x2C000000, // cmpwi r0, 0
        0x4182FFDC, // beq loop
        0x4E800020  // blr
    ];

    [Theory]
    [InlineData(0x7C6C42E6u, 0)] // mftb r3
    [InlineData(0xEC6100B2u, 1)] // fmuls f3, f1, f2
    public void WaitWhoseTimeoutDoesSomethingIsServiced(uint step, int mode)
    {
        var function = Service(out var count, (Entry, WaitWithTimeout(step, 0x7C032040))); // cmplw r3, r4

        Assert.Equal(1, count);
        Assert.Equal(mode, Mode(function!));
        Validate(function!);
    }

    [Fact]
    public void WaitForADrawTokenIsServiced()
    {
        var function = Service(out var count, (Entry,
        [
            0x9421FFF0, // stwu r1, -16(r1)
            0x7C0802A6, // mflr r0
            0x90010014, // stw r0, 20(r1)
            0x480005F5, // loop: bl GXReadDrawSync
            0x5460043E, // clrlwi r0, r3, 16
            0x2800BEEF, // cmplwi r0, 0xbeef
            0x4082FFF4, // bne loop
            0x80010014, // lwz r0, 20(r1)
            0x7C0803A6, // mtlr r0
            0x38210010, // addi r1, r1, 16
            0x4E800020  // blr
        ]));

        Assert.Equal(1, count);
        Assert.Equal(0, Mode(function!));
        Validate(function!);
    }

    [Fact]
    public void WaitThatCountsItsPassesIsLeftAlone()
    {
        Assert.Null(Service(out var count, (Entry, WaitWithTimeout(0x38A50001, 0x7C052040)))); // addi r5, r5, 1; cmplw r5, r4
        Assert.Equal(0, count);
    }

    public static TheoryData<string, uint[]> LoopsWithProgress => new()
    {
        { "wake successive queues", [
            0x387F0000, // loop: addi r3, r31, 0
            0x480004FD, // bl OSWakeupThread
            0x3BFF0008, // addi r31, r31, 8
            0x4BFFFFF4] }, // b loop
        { "counter", [
            0x38600064, // li r3, 100
            0x3863FFFF, // loop: addi r3, r3, -1
            0x2C030000, // cmpwi r3, 0
            0x4082FFF8, // bne loop
            0x4E800020] },
        { "ctr", [
            0x38600064, // li r3, 100
            0x7C6903A6, // mtctr r3
            0x42000000, // loop: bdnz loop
            0x4E800020] },
        { "flag or timeout", [
            0x3C808040, // lis r4, 0x8040
            0x80040000, // loop: lwz r0, 0(r4)
            0x2C000000, // cmpwi r0, 0
            0x4C820020, // bnelr
            0x3863FFFF, // addi r3, r3, -1
            0x2C030000, // cmpwi r3, 0
            0x4082FFEC, // bne loop
            0x4E800020] },
        { "store", [
            0x3C808040, // lis r4, 0x8040
            0x80040000, // loop: lwz r0, 0(r4)
            0x90040004, // stw r0, 4(r4)
            0x2C000000, // cmpwi r0, 0
            0x4182FFF4, // beq loop
            0x4E800020] },
        { "array search", [
            0x3C808040, // lis r4, 0x8040
            0x84040004, // loop: lwzu r0, 4(r4)
            0x2C000000, // cmpwi r0, 0
            0x4082FFF8, // bne loop
            0x4E800020] },
        { "list search", [
            0x3C808040, // lis r4, 0x8040
            0x80840000, // loop: lwz r4, 0(r4)
            0x2C040000, // cmpwi r4, 0
            0x4082FFF8, // bne loop
            0x4E800020] },
        { "conditional stack write", [
            0x3C808040, // lis r4, 0x8040
            0x80040000, // loop: lwz r0, 0(r4)
            0x2C000000, // cmpwi r0, 0
            0x41820008, // beq check
            0x90010008, // stw r0, 8(r1)
            0x80A10008, // check: lwz r5, 8(r1)
            0x2C050000, // cmpwi r5, 0
            0x4182FFE8, // beq loop
            0x4E800020] },
        { "float counter read through a stack pointer copy", [
            0x9421FFF0, // stwu r1, -16(r1)
            0x38810008, // addi r4, r1, 8
            0xD0210008, // stfs f1, 8(r1)
            0xC0240000, // loop: lfs f1, 0(r4)
            0xEC21102A, // fadds f1, f1, f2
            0xD0210008, // stfs f1, 8(r1)
            0xFC011840, // fcmpo cr0, f1, f3
            0x4180FFF0, // blt loop
            0x38210010, // addi r1, r1, 16
            0x4E800020] },
        { "counter on the stack", [
            0x3C808040, // lis r4, 0x8040
            0x80A10008, // loop: lwz r5, 8(r1)
            0x38A50001, // addi r5, r5, 1
            0x90A10008, // stw r5, 8(r1)
            0x80040000, // lwz r0, 0(r4)
            0x2C000000, // cmpwi r0, 0
            0x4182FFEC, // beq loop
            0x4E800020] }
    };

    [Theory]
    [MemberData(nameof(LoopsWithProgress))]
    public void LoopsThatMakeProgressAreLeftAlone(string kind, uint[] code)
    {
        Assert.True(Service(out var count, (Entry, code)) is null, kind);
        Assert.Equal(0, count);
    }

    // the callees have to stay calls
    private static readonly TranslationOptions Options = TranslationOptions.Default with { EnableLeafInlining = false };

    private static IrFunction? Service(out int count, params (uint Address, uint[] Code)[] functions)
    {
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage(
            [.. Words(functions), (DisableInterrupts, 0x4E800020), (RestoreInterrupts, 0x4E800020), (WakeupThread, 0x4E800020), (ReadDrawSync, 0x4E800020)]));
        var bodies = functions.ToDictionary(
            static function => function.Address,
            function => translator.Discover(function.Address, Options).Ssa.Function);
        var loops = new PollLoops(
            bodies,
            static address => address is DisableInterrupts or RestoreInterrupts or WakeupThread or ReadDrawSync,
            static name => name switch
            {
                "OSDisableInterrupts" => [DisableInterrupts],
                "OSRestoreInterrupts" => [RestoreInterrupts],
                "OSWakeupThread" => [WakeupThread],
                "GXReadDrawSync" => [ReadDrawSync],
                _ => []
            });
        return loops.AddServiceCalls(Entry, out count);
    }

    private static (uint Address, uint Value)[] Words(params (uint Address, uint[] Code)[] functions) => functions
        .SelectMany(static function => function.Code.Select((word, index) => (function.Address + (uint)index * 4, word)))
        .ToArray();

    private static void Validate(IrFunction function) => new SsaResult(function, IrCfg.Build(function)).ValidateUseDef();

    private static bool IsService(IrInstruction instruction) => instruction is IrCall { Target: PollLoops.ServiceHelper };

    private static long? Mode(IrFunction function) => function.Blocks
        .SelectMany(static block => block.Instructions)
        .OfType<IrCall>()
        .Single(IsService)
        .Arguments[0].Constant;
}
