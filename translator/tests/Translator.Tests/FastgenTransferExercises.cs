using Translator.Core.Ir;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

// the check around a group also emits a cold copy. each inner access needs a separate
// program where it can run with a valid pointer and without relying on a failed check.
internal static class FastgenTransferExercises
{
    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");
    private static readonly (int Width, bool Float)[] Forms =
        [(1, false), (2, false), (4, false), (4, true), (8, true)];

    public static IEnumerable<Exercise> All() => Transfers().Concat(AfterRead()).Concat(Fills());

    private static IEnumerable<Exercise> Guarded(string name, IrInstruction[] operations)
    {
        yield return new(name, operations);
        yield return new(name + "-group", [
            new IrStore(new IrAddress("r3", 96), IrValue.Imm(1), 1),
            .. operations,
            new IrStore(new IrAddress("r3", 104), IrValue.Imm(2), 1)
        ]);
    }

    private static IEnumerable<Exercise> Transfers()
    {
        foreach (var (width, floating) in Forms)
        foreach (var mode in new[] { "base", "offset", "address", "stack" })
        {
            int displacement = mode == "offset" ? 16 : 0;
            IrInstruction[] setup = mode == "address" ? [new IrAssign("r4", IrValue.Imm(0x80502000))] : [];
            IrAddress source = new("r4", displacement);
            IrAddress destination = mode switch
            {
                "address" => new("r4", 16),
                "stack" => new("r1", 16),
                _ => new("r3", displacement)
            };
            var tag = $"transfer-{mode}-{(floating ? "f" : "i")}{width * 8}";
            string register = floating ? "f1" : "r5";
            var load = new IrLoad(register, source, width);
            var store = new IrStore(destination, IrValue.Register(register), width);
            foreach (var example in Guarded(tag, [.. setup, load, store]))
                yield return example;
            if (width == 1) continue;
            // the next mr/fmr kills the transferred value, making byte-order forwarding possible.
            var overwrite = new IrAssign(register, floating ? F(2) : R(3));
            foreach (var example in Guarded(tag + "-forward", [.. setup, load, store, overwrite]))
                yield return example;
        }
    }

    private static IEnumerable<Exercise> AfterRead()
    {
        // only a completed integer load from the same address can witness the store.
        foreach (var (width, floating) in Forms)
        foreach (int offset in new[] { 0, 12 })
        foreach (bool constant in floating ? new[] { false } : new[] { false, true })
        {
            var at = new IrAddress("r4", offset);
            var load = new IrLoad("r5", at, Math.Min(width, 4));
            var value = constant ? IrValue.Imm(0x5A) : floating ? F(1) : R(3);
            var name = $"witness-{width}-{floating}-{offset}-{constant}";
            foreach (var example in Guarded(name, [load, new IrStore(at, value, width)]))
                yield return example;
        }
    }

    private static IEnumerable<Exercise> Fills()
    {
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int count in new[] { 2, 4, 7, 17 })
        foreach (string mode in new[] { "base", "stack", "address", "resolved" })
        {
            var constant = count is 2 or 7;
            var value = constant ? IrValue.Imm(width == 1 ? 0x5A : 0x1234) : R(5);
            var register = mode == "stack" ? "r1" : "r4";
            int start = count is 2 or 4 ? 0 : 8;
            var ops = new List<IrInstruction>();
            if (mode == "address") ops.Add(new IrAssign("r4", IrValue.Imm(0x80502000)));
            if (mode == "resolved")
                ops.Add(new IrResolveGuestMemoryRange("guest_range_0", R(4), start, count * width, false, true));
            for (int i = 0; i < count; ++i)
            {
                var address = new IrAddress(register, start + i * width);
                if (mode == "resolved")
                {
                    // a live integer update separates adjacent stores before the pair lowering.
                    if (i != 0)
                        ops.Add(new IrBinary("r3", R(3), IrValue.Imm(i + 2), "mul"));
                    ops.Add(new IrResolvedStore("guest_range_0", address, i * width, value, width));
                }
                else
                    ops.Add(new IrStore(address, value, width));
            }
            var tag = $"run-{mode}-{width}-{count}";
            if (mode is "stack" or "address")
            {
                foreach (var example in Guarded(tag, ops.ToArray()))
                    yield return example;
            }
            else
                yield return new(tag, ops.ToArray());
        }
    }

    public static IEnumerable<(Exercise Exercise, int Live, bool Jump)> IndividualChecks()
    {
        // consecutive stack stores coalesce into a fill. keep a single store of the same
        // width at each address, before the large reduction so the source stays in a register.
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int offset in new[] { 0, 12 })
        {
            foreach (bool constant in new[] { false, true })
            {
                var value = constant ? IrValue.Imm(31) : R(5);
                var name = $"single-stack-{width}-{offset}-{constant}";
                var op = new IrStore(new IrAddress("r1", offset), value, width);
                yield return (new(name, [op], BeforePressure: true), 0, true);
                yield return (new(name, [op], BeforePressure: true), 24, true);
            }

            // the following read keeps the address live without adding a second guarded store.
            var checkedStore = new Exercise($"store-read-{width}-{offset}", [
                new IrStore(new IrAddress("r4", offset), IrValue.Imm(31), width),
                new IrLoad("r3", new IrAddress("r4", 32), 4)]);
            foreach (int count in new[] { 4, 5, 6 })
                yield return (checkedStore, count, false);
        }

        foreach (var example in Transfers().Where(e => e.Ops.OfType<IrStore>().Count() == 1))
        {
            if (example.Ops.Last() is IrAssign)
                yield return (example with { Name = example.Name + "-start", BeforePressure = true }, 24, true);
            if (example.Ops.OfType<IrStore>().Single().Address.Base == "r3" ||
                !example.Ops.OfType<IrLoad>().Any(l => l.Destination == "f1" && l.SizeBytes == 4)) continue;
            var single = CheckedTransfer(example, example.Name + "-single-check", 1, 96);
            foreach (int count in new[] { 0, 5 })
                yield return (single, count, false);
        }

        foreach (bool constant in new[] { false, true })
        foreach (int count in new[] { 3, 6, 10 })
            yield return (new($"single-resolved-byte-{constant}", [
                new IrResolveGuestMemoryRange("guest_range_0", R(4), 0, 1, false, true),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, constant ? IrValue.Imm(31) : R(5), 1)
            ], BeforePressure: true), count, true);

        // both words are aligned. only the span crossing zero needs the fallback.
        foreach (long start in new[] { -8L, 0x80502000L })
        foreach (int count in new[] { 0, 24 })
            yield return (new($"constant-span-{start}", [
                new IrAssign("r4", IrValue.Imm(start)),
                new IrResolveGuestMemoryRange("guest_range_0", R(4), 0, 16, false, true),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, R(3), 4),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 12), 12, R(5), 4)
            ]), count, false);

        foreach (int count in new[] { 14, 31 })
        {
            var shifts = new List<IrInstruction>();
            for (int i = 1; i <= count; i++)
                shifts.Add(new IrBinary($"shift{i}", R(4), IrValue.Imm(i), "shl"));
            for (int i = 1; i <= count; i++)
                shifts.Add(new IrBinary("r3", R(3), IrValue.Register($"shift{i}"), "xor"));
            yield return (new($"shift-reduce-{count}", shifts.ToArray()), 0, false);
        }

        // the absolute copy keeps the checked address live, without sharing its guard.
        var copy = Transfers().Single(e => e.Name == "transfer-address-f32");
        foreach (int width in new[] { 1, 2, 4 })
        foreach (int offset in new[] { 0, 12 })
            yield return (CheckedTransfer(copy, $"store-copy-read-{width}-{offset}", width, offset), 5, false);

        foreach (int live in new[] { 0, 24 })
        {
            foreach (bool resolved in new[] { false, true })
            {
                var ops = FastgenBackendCorpus.AscendingFill(resolved, 12, true, 4, false);
                var crossing = new Exercise($"page-crossing-{resolved}", ops);
                yield return (crossing, live, true);
                if (resolved) yield return (crossing, live, false);
            }
            foreach (bool grouped in new[] { false, true })
                yield return (StackFills(grouped), live, true);
        }

        // the crossing jump takes the scalar path. keep its single-page counterpart too.
        yield return (new("page-inside-jump", FastgenBackendCorpus.AscendingFill(false, 12, false, 4, false)), 0, true);

        foreach (bool wrap in new[] { false, true })
        {
            foreach (int width in new[] { 1, 2, 4 })
            foreach (int count in new[] { 2, 14, 32 })
            {
                var stores = StackStores(width, count, wrap);
                yield return (stores, 0, false);
                if (width == 4) yield return (stores, 0, true);
            }

            // match the jump frames of the nonvolatile save groups.
            foreach (var words in FastgenOperandExercises.StackWords())
            {
                if (words.Ops[0] is not IrResolveGuestMemoryRange { MinOffset: 0 } ||
                    words.Ops[1] is not IrResolvedStorePair) continue;
                var save = new Exercise($"{words.Name}-temporary-{wrap}", [
                    new IrAssign("saved_stack", R(1)),
                    new IrAssign("r1", IrValue.Imm(wrap ? -4L : 0x80502000L)),
                    .. words.Ops,
                    new IrAssign("r1", IrValue.Register("saved_stack"))
                ]);
                foreach (int live in new[] { 0, 24 }) yield return (save, live, true);
            }
        }

        foreach (bool wrap in new[] { false, true })
        {
            // finish the stores before the products compete for their registers.
            foreach (int width in new[] { 1, 2, 4 })
                yield return (RegisterStackStores(width, wrap), 24, false);

            // saving the stack and a relative address before setjmp gives the incoming
            // values real uses across TakeLanding, before the landing path reloads them.
            var words = FastgenOperandExercises.StackWords().Single(e => e.Name == "stack-words-2-0-False");
            var save = new Exercise($"jump-stack-pair-{wrap}", [
                new IrAssign("saved_stack", R(1)),
                new IrAssign("r1", IrValue.Imm(wrap ? -4L : 0x80502000L)),
                .. words.Ops,
                new IrAssign("r1", IrValue.Register("saved_stack"))
            ], BeforeJump: [
                new IrStore(new IrAddress("r1", -12), R(1), 4),
                new IrStore(new IrAddress("r1", -8), R(30), 4),
                new IrBinary("relative", R(30), R(1), "sub"),
                new IrStore(new IrAddress("r1", -4), IrValue.Register("relative"), 4)
            ]);
            yield return (save, 0, true);
        }
    }

    private static Exercise RegisterStackStores(int width, bool wrap)
    {
        const string range = "guest_range_0";
        return new($"register-stack-{width}-{wrap}", [
            new IrAssign("saved_stack", R(1)),
            new IrBinary("r1", R(1), IrValue.Imm(4), "and"),
            new IrBinary("r1", R(1), IrValue.Imm(wrap ? -8L : 0x80502000L), "or"),
            new IrResolveGuestMemoryRange(range, R(1), 0, 8 + width, false, true),
            new IrResolvedStore(range, new IrAddress("r1", 0), 0, R(4), width),
            new IrResolvedStore(range, new IrAddress("r1", 8), 8, R(5), width),
            new IrAssign("r1", IrValue.Register("saved_stack"))
        ], BeforePressure: true);
    }

    private static Exercise StackStores(int width, int count, bool wrap)
    {
        // the range can wrap on hosts without a stack alias. no individual access wraps.
        // keeping the values live together forces both register and spilled slow writes.
        var ops = new List<IrInstruction> { new IrAssign("saved_stack", R(1)) };
        for (int i = 0; i < count; i++)
            ops.Add(new IrBinary($"word{i}", R(5), IrValue.Imm(3 + 2 * i), "mul"));
        ops.Add(new IrBinary("r1", R(1), IrValue.Imm(4), "and"));
        ops.Add(new IrBinary("r1", R(1), IrValue.Imm(wrap ? -8L : 0x80502000L), "or"));
        const string range = "guest_range_0";
        ops.Add(new IrResolveGuestMemoryRange(range, R(1), 0, (count - 1) * 8 + width, false, true));
        for (int i = 0; i < count; i++)
            ops.Add(new IrResolvedStore(range, new IrAddress("r1", i * 8), i * 8,
                IrValue.Register($"word{i}"), width));
        ops.Add(new IrAssign("r1", IrValue.Register("saved_stack")));
        return new($"stack-stores-{width}-{count}-{wrap}", ops.ToArray());
    }

    private static Exercise StackFills(bool grouped)
    {
        // keep the incoming stack pointer intact. sample a page at regular intervals,
        // alternating guards so a check cannot extend into the next group.
        var ops = new List<IrInstruction>();
        for (int offset = 0; offset < 4096; offset += 512)
        {
            string guard = offset % 1024 == 0 ? "r3" : "r4";
            if (grouped) ops.Add(new IrStore(new IrAddress(guard, 96), IrValue.Imm(1), 1));
            for (int i = 0; i < 32; i++)
                ops.Add(new IrStore(new IrAddress("r1", offset + 16 + i * 4), R(5), 4));
            if (grouped) ops.Add(new IrStore(new IrAddress(guard, 104), IrValue.Imm(2), 1));
        }
        return new($"stack-fills-{grouped}", ops.ToArray());
    }

    private static Exercise CheckedTransfer(Exercise transfer, string name, int width, int offset) =>
        new(name, [
            new IrStore(new IrAddress("r3", offset), IrValue.Imm(1), width),
            .. transfer.Ops, new IrLoad("r6", new IrAddress("r3", 104), 1)
        ]);
}
