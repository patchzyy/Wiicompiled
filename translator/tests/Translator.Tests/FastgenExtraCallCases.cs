using Translator.Core.Ir;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenExtraCallCases
{
    internal const uint Start = 0x80D00000;

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = Start;
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int live in new[] { 0, 10, 24 })
        {
            var fifo = new Exercise($"fifo-{width}", [
                new IrAssign("r3", IrValue.Imm(0xCC008000)),
                new IrStore(new IrAddress("r3", 0), IrValue.Register("r4"), width)
            ]);
            yield return new Plan(pc, fifo, live, false);
            pc += 0x200;
        }

        // use the existing guest bodies, registered natives and state-free leaves.
        // the saved result spans the call and feeds two different output registers.
        foreach (uint target in new uint[] { 0x80080100, FastgenModCorpus.GuardedInitializer,
                     0x8008E000, 0x8008E040, 0x8008E080, 0x8008E0C0, 0x8008E140,
                     0x80083000, 0x80083040, 0x80083080, 0x80083200 })
        foreach (int live in new[] { 0, 24 })
        {
            var saved = IrValue.Register("saved");
            var call = new Exercise($"across-call-{target:X8}", [
                new IrBinary("saved", IrValue.Register("r3"), IrValue.Register("r4"), "xor"),
                new IrCall("", $"func_{target:X8}", []),
                new IrBinary("r3", IrValue.Register("r3"), saved, "add"),
                new IrBinary("r5", IrValue.Register("r5"), saved, "xor")
            ], StateFree: false);
            yield return new Plan(pc, call, live, false);
            pc += 0x200;
            if (live == 0) continue;
            yield return new Plan(pc, call with { Name = call.Name + "-early", BeforePressure = true }, live, false);
            pc += 0x200;
        }

        // the cold copy of a grouped transfer cannot demonstrate a successful checked store.
        // keep the address live across an independent copy and run the store on its own.
        foreach (var (exercise, live, jump) in FastgenTransferExercises.IndividualChecks())
        {
            if (!exercise.Name.StartsWith("store-copy-read-", StringComparison.Ordinal)) continue;
            yield return new Plan(pc, exercise, live, jump);
            pc += 0x200;
        }
    }
}
