using Translator.Core.Ir;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenPressureExercises
{
    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");

    public static IEnumerable<Exercise> All() =>
        Memory().Concat(Resolved()).Concat(Integer()).Concat(Floating()).Concat(Calls()).Concat(Branches())
            .Concat(IndependentStores());

    private static IEnumerable<Exercise> Memory()
    {
        // r1 is the known stack. r3 is a runtime pointer, or the fixed MEM1 address loaded below.
        foreach (var (name, register, start) in new[] { ("base", "r3", 0), ("offset", "r3", 12),
                     ("stack", "r1", 16), ("absolute", "r3", 0) })
        {
            IrInstruction[] setup = name == "absolute" ? [new IrAssign("r3", IrValue.Imm(0x80501000))] : [];
            foreach (var (width, floating) in new[] { (1, false), (2, false), (4, false), (4, true), (8, true) })
            {
                var tag = $"{name}-{(floating ? "float" : "int")}{width * 8}";
                IrAddress At(int offset) => new(register, start + offset);
                var value = floating ? F(1) : R(5);
                yield return new(tag + "-store", [.. setup, new IrStore(At(0), value, width)]);
                yield return new(tag + "-copy", [.. setup,
                    new IrLoad(floating ? "f1" : "r5", new IrAddress("r4", start), width),
                    new IrStore(At(0), value, width)]);
                yield return new(tag + "-scatter", [.. setup,
                    new IrStore(At(0), value, width), new IrStore(At(16), value, width),
                    new IrStore(At(32), value, width)]);
                if (!floating)
                {
                    var constant = IrValue.Imm(0x5A);
                    yield return new(tag + "-constant", [.. setup, new IrStore(At(0), constant, width)]);
                    yield return new(tag + "-fill", [.. setup,
                        .. Enumerable.Range(0, 4).Select(i => new IrStore(At(i * width), constant, width))]);
                }
            }
            // real psq sources and destinations, including a fixed absolute pair store in a called clone.
            foreach (var load in new[] { false, true })
            {
                var zero = IrValue.Imm(0);
                var pointer = IrValue.Register(register);
                IrInstruction[] displacement = start == 0 ? [] :
                    [new IrBinary("pair_address", pointer, IrValue.Imm(start), "add")];
                var at = start == 0 ? pointer : IrValue.Register("pair_address");
                var operation = load
                    ? new IrCall("f1", "PPC_PsqLKnown_00000000", [at, zero, zero])
                    : new IrCall("", "PPC_PsqStKnown_00000000", [at, F(1), zero, zero]);
                yield return new($"{name}-pair-{(load ? "load" : "store")}", [.. setup, .. displacement, operation]);
                if (!load)
                    yield return new($"{name}-pair-copy", [.. setup, .. displacement,
                        new IrCall("f1", "PPC_PsqLKnown_00000000", [R(4), zero, zero]), operation]);
            }
        }
    }

    private static IEnumerable<Exercise> Resolved()
    {
        foreach (int width in new[] { 1, 2, 4, 8 })
        foreach (bool constant in new[] { false, true })
        foreach (int count in new[] { 1, 4 })
        {
            var source = constant ? IrValue.Imm(0x5A) : width == 8 ? F(1) : R(5);
            var stores = Enumerable.Range(0, count).Select(i =>
                new IrResolvedStore("guest_range_0", new IrAddress("r3", i * width), i * width, source, width));
            yield return new($"resolved-{width}-{constant}-{count}", [
                new IrResolveGuestMemoryRange("guest_range_0", R(3), 0, count * width, false, true), .. stores]);
        }
    }

    private static IEnumerable<Exercise> Integer()
    {
        foreach (var op in new[] { "add", "sub", "mul", "mulhw", "mulhwu", "and", "andc", "or", "orc",
                     "xor", "eqv", "nor", "nand", "ppc_slw", "ppc_srw", "ppc_sraw", "div", "divu" })
        foreach (var immediate in new[] { false, true })
            yield return new($"{op}-{immediate}", [new IrBinary("r3", R(4), immediate ? IrValue.Imm(7) : R(5), op)]);
        foreach (var op in new[] { "sext", "sext16", "not", "shl", "shr", "sar" })
            yield return new(op, [new IrBinary("r3", R(4), IrValue.Imm(8), op)]);
        yield return new("count-leading", [new IrCall("r3", "PPC_Cntlzw", [R(4)])]);
        foreach (bool unsigned in new[] { false, true })
        foreach (bool immediate in new[] { false, true })
            yield return new($"compare-{unsigned}-{immediate}", [
                new IrSetCrField(0, R(4), immediate ? IrValue.Imm(7) : R(5), unsigned),
                new IrAssign("r3", IrValue.Register("cr0"))]);
    }

    private static IEnumerable<Exercise> Floating()
    {
        foreach (var op in new[] { "add", "sub", "mul", "fdiv", "fabs", "fneg", "frsp", "fctiwz" })
            yield return new("double-" + op, [new IrBinary("f1", F(1), F(2), op)]);
        foreach (var op in new[] { "Fadds", "Fsubs", "Fmuls", "Fdivs", "PsAdd", "PsSub", "PsMul", "PsDiv",
                     "PsMerge00", "PsMerge01", "PsMerge10", "PsMerge11" })
        {
            yield return new(op, [new IrCall("f1", "PPC_" + op, [F(1), F(2)])]);
            yield return new(op + "-shared", [
                new IrStore(new IrAddress("r3", 0), F(1), 8),
                new IrCall("f1", "PPC_" + op, [F(1), F(2)]),
                new IrStore(new IrAddress("r3", 16), F(1), 8)]);
        }
        foreach (var op in new[] { "Fmadd", "Fmsub", "Fnmadd", "Fnmsub", "Fmadds", "Fmsubs", "Fnmadds", "Fnmsubs",
                     "PsMadd", "PsMsub", "PsNmadd", "PsNmsub", "PsSum0", "PsSum1" })
            yield return new(op, [new IrCall("f1", "PPC_" + op, [F(1), F(2), F(3)])]);
    }

    private static IEnumerable<Exercise> Calls()
    {
        // same translated, guarded, native, typed and registry entries as the ordinary call sweep.
        foreach (uint address in new uint[] { 0x80080100, 0x80080000, 0x8008E000, 0x8008E040, 0x8008E080, 0x8008E140,
                     0x80083000, 0x80083040, 0x80083080 })
            yield return new($"call-{address:X8}", [
                new IrCall("", $"func_{address:X8}", []),
                new IrBinary("r3", R(3), IrValue.Imm(1), "add")], StateFree: false);
    }

    private static IEnumerable<Exercise> Branches()
    {
        foreach (var condition in new[] { "beq", "bne", "blt", "bge", "bgt", "ble" })
        {
            foreach (bool unsigned in new[] { false, true })
            foreach (bool immediate in new[] { false, true })
                yield return new($"{condition}-{unsigned}-{immediate}", [
                    new IrSetCrField(0, R(4), immediate ? IrValue.Imm(7) : R(5), unsigned)], Condition: condition);
            yield return new(condition + "-double", [new IrSetCrField(0, F(1), F(2), false)], Condition: condition);
        }
    }

    // the checked copy of several stores only runs on a failed shared guard. use one valid
    // address per guard so the individual write can run with both registers and stack slots.
    private static IEnumerable<Exercise> IndependentStores()
    {
        foreach (var width in new[] { 1, 2, 4 })
        foreach (var constant in new[] { false, true })
        {
            var value = constant ? IrValue.Imm(0x5A) : R(5);
            foreach (var offset in new[] { 0, 12 })
                yield return new($"early-store-{width}-{constant}-{offset}",
                    [new IrStore(new IrAddress("r3", offset), value, width)], BeforePressure: true);

            if (width == 1) continue;
            yield return new($"early-resolved-{width}-{constant}", [
                new IrResolveGuestMemoryRange("guest_range_0", R(3), 0, width, false, true),
                new IrResolvedStore("guest_range_0", new IrAddress("r3", 0), 0, value, width)
            ], BeforePressure: true);

            var ranges = new List<IrInstruction>();
            const int count = 14;
            for (int i = 0; i < count; ++i)
                ranges.Add(new IrResolveGuestMemoryRange($"guest_range_{i}", R(3), i * 8, width, false, true));
            for (int i = 0; i < count; ++i)
                ranges.Add(new IrResolvedStore($"guest_range_{i}", new IrAddress("r3", i * 8), 0, value, width));
            yield return new($"independent-resolved-{width}-{constant}", ranges.ToArray());
        }
    }
}
