using Translator.Core.Ir;

namespace Translator.Tests;

internal static class FastgenBackendCorpus
{
    public static IEnumerable<IrBasicBlock[]> Bodies()
    {
        var pointer = IrValue.Register("r3");
        var zero = IrValue.Imm(0);
        foreach (var bytes in new[] { 1, 2, 4 })
        foreach (var value in new[] { IrValue.Imm(0x01234567), IrValue.Register("r4") })
        foreach (var resolved in new[] { false, true })
        {
            // outward stores must keep their first fault. the gap before the last keeps a shared individual store.
            var stores = new List<IrInstruction>();
            if (resolved)
                stores.Add(new IrResolveGuestMemoryRange("guest_range_0", pointer, 0, 7 * bytes, false, true));
            foreach (var index in new[] { 2, 3, 1, 4, 0, 6 })
            {
                // keep the translator from combining the first two into one WriteResolvedPair.
                if (resolved && index == 3)
                    stores.Add(new IrBinary("r5", IrValue.Register("r5"), IrValue.Imm(3), "mul"));
                var offset = index * bytes;
                var address = new IrAddress("r3", offset);
                stores.Add(resolved
                    ? new IrResolvedStore("guest_range_0", address, offset, value, bytes)
                    : new IrStore(address, value, bytes));
            }
            stores.Add(new IrReturn(null));
            yield return [new IrBasicBlock("entry", stores)];
        }

        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrCall("f1", "PPC_PsqLKnown_00000000", [pointer, zero, zero]),
                new IrCall("f2", "PPC_PsqLKnown_00000000", [pointer, zero, zero]),
                new IrCall("", "PPC_PsqStKnown_00000000", [pointer, IrValue.Register("f1"), zero, zero]),
                new IrCall("", "PPC_PsqStKnown_00000000", [pointer, IrValue.Register("f2"), zero, zero]),
                new IrCall("", "PPC_PsqStKnown_00000000", [pointer, IrValue.Register("f5"), zero, zero]),
                new IrCall("", "PPC_PsqStKnown_00000000", [pointer, IrValue.Register("f6"), zero, zero]),
                new IrReturn(null)
            ])
        ];

        // keep every product live until the reduction. the larger frame crosses the stack probe threshold.
        foreach (var count in new[] { 48, 550 })
        {
            var instructions = new List<IrInstruction>();
            for (var i = 0; i < count; ++i)
                instructions.Add(new IrBinary($"product{i}", pointer, IrValue.Imm(i + 3), "mul"));
            for (var i = 0; i < count; ++i)
                instructions.Add(new IrBinary("r4", IrValue.Register("r4"), IrValue.Register($"product{i}"), "xor"));
            instructions.Add(new IrReturn(null));
            yield return [new IrBasicBlock("entry", instructions)];
        }

        // the cold copy of a shared host check always has a null pointer. exercise the individual
        // checks with a valid pointer by giving each range exactly one store.
        foreach (var bytes in new[] { 1, 2, 4 })
        {
            var constant = IrValue.Imm(0x01234567);
            yield return
            [
                new IrBasicBlock("entry",
                [
                    new IrStore(new IrAddress("r3", 0), constant, bytes),
                    new IrStore(new IrAddress("r4", 8), constant, bytes),
                    new IrReturn(null)
                ])
            ];
            yield return IndependentRanges(bytes, constant, 1);
            yield return IndependentRanges(bytes, IrValue.Register("r4"), 1);
        }
        yield return IndependentRanges(8, IrValue.Register("f1"), 1);

        // keep the pointers live together to exercise spills in small and large frames.
        foreach (var bytes in new[] { 2, 4, 8 })
            yield return IndependentRanges(bytes, IrValue.Register(bytes == 8 ? "f1" : "r4"), 14);
        yield return IndependentRanges(4, IrValue.Register("r4"), 36);
        yield return IndependentRanges(8, IrValue.Imm(0x0123456789ABCDEF), 1);
    }

    public static IrInstruction[] AscendingFill(bool resolved, int count, bool crossing, int width, bool constant)
    {
        var pointer = IrValue.Register("r3");
        var value = constant ? IrValue.Imm(0x01234567) : IrValue.Register("r4");
        var instructions = new List<IrInstruction>
        {
            new IrBinary("r3", pointer, IrValue.Imm(0x000FF000), "and"),
            // even twelve bytes cross the page, but no individual element does.
            new IrBinary("r3", pointer, IrValue.Imm(crossing ? 0x80600FF8 : 0x80600000), "or")
        };
        if (resolved)
            instructions.Add(new IrResolveGuestMemoryRange("guest_range_0", pointer, 0, count * width, false, true));
        for (int i = 0; i < count; i++)
        {
            var address = new IrAddress("r3", i * width);
            // a live update keeps adjacent words from becoming a single pair write.
            if (resolved && i != 0)
                instructions.Add(new IrBinary("r5", IrValue.Register("r5"), IrValue.Imm(i + 2), "mul"));
            instructions.Add(resolved
                ? new IrResolvedStore("guest_range_0", address, i * width, value, width)
                : new IrStore(address, value, width));
        }
        // reading back a word keeps the ordinary stores out of automatic range lowering.
        if (!resolved) instructions.Add(new IrLoad("r5", new IrAddress("r3", 0), width));
        return instructions.ToArray();
    }

    public static IEnumerable<IrBasicBlock[]> NativeSingleRanges()
    {
        // a rounded single stays in a float register through the native store.
        var f1 = IrValue.Register("f1");
        foreach (var count in new[] { 1, 14 })
            yield return IndependentRanges(4, f1, count,
                new IrLoad("f1", new IrAddress("r4", 0), 4),
                new IrCall("f1", "PPC_Fadds", [f1, f1]));
    }

    private static IrBasicBlock[] IndependentRanges(int bytes, IrValue value, int count, params IrInstruction[] prefix)
    {
        var instructions = new List<IrInstruction>(prefix);
        for (var i = 0; i < count; ++i)
            instructions.Add(new IrResolveGuestMemoryRange($"guest_range_{i}", IrValue.Register("r3"),
                (i + 1) * 8, bytes, false, true));
        for (var i = 0; i < count; ++i)
            instructions.Add(new IrResolvedStore($"guest_range_{i}", new IrAddress("r3", (i + 1) * 8), 0, value, bytes));
        instructions.Add(new IrReturn(null));
        return [new IrBasicBlock("entry", instructions)];
    }
}
