using Translator.Core.Ir;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenOperandExercises
{
    private static IrValue R(int index) => IrValue.Register($"r{index}");
    private static IrValue F(int index) => IrValue.Register($"f{index}");

    public static IEnumerable<Exercise> StackWords()
    {
        foreach (int count in new[] { 2, 4, 8 })
        foreach (int start in new[] { 0, 16 })
        foreach (bool load in new[] { false, true })
        {
            const string range = "guest_range_0";
            var instructions = new List<IrInstruction>
            {
                new IrResolveGuestMemoryRange(range, R(1), start, count * 4, load, !load)
            };
            for (int i = 0; i < count; i += 2)
            {
                var first = new IrAddress("r1", start + i * 4);
                var second = new IrAddress("r1", start + i * 4 + 4);
                int register = 32 - count + i;
                instructions.Add(load
                    ? new IrResolvedLoadPair($"r{register}", $"r{register + 1}", range, first, second, i * 4, 4)
                    : new IrResolvedStorePair(range, first, second, i * 4, R(register), R(register + 1), 4));
            }
            yield return new($"stack-words-{count}-{start}-{load}", instructions.ToArray(), StateFree: count == 2);
        }
    }

    public static IEnumerable<Exercise> Carry()
    {
        foreach (var right in new[] { R(5), IrValue.Imm(7) })
        {
            var name = right.Kind;
            yield return new("carry-add-" + name, [
                new IrBinary("r3", R(4), right, "add"),
                new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), right, IrValue.Imm(0)])]);
            yield return new("carry-sub-" + name, [
                new IrBinary("r3", right, R(4), "sub"),
                new IrCall("xer", "PPC_UpdateCarrySub", [right, R(4)])]);
            yield return new("carry-shift-" + name, [
                new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(4), right]),
                new IrBinary("r3", R(4), right, "ppc_sraw")]);
        }
    }

    public static IEnumerable<Exercise> Floating(int[] counts)
    {
        foreach (int samples in counts)
        foreach (var (family, operations) in Arithmetic())
        foreach (bool group in new[] { false, true })
        {
            var instructions = new List<IrInstruction>();
            if (group) instructions.Add(new IrStore(new IrAddress("r3", 0), IrValue.Imm(1), 4));
            instructions.AddRange(operations);
            if (group) instructions.Add(new IrStore(new IrAddress("r3", 8), F(1), 8));
            yield return new($"samples-{family}-{samples}-{group}", Sampled(samples, instructions));
        }
    }

    public static IEnumerable<Exercise> NativeSingles()
    {
        foreach (int samples in new[] { 0, 12, 24 })
        foreach (string destination in new[] { "r1", "r3", "r4" })
        foreach (int count in new[] { 1, 4, 7 })
        foreach (bool group in new[] { false, true })
        {
            var instructions = new List<IrInstruction>();
            if (group) instructions.Add(new IrStore(new IrAddress("r3", 96), IrValue.Imm(1), 1));
            instructions.Add(new IrLoad("f1", new IrAddress("r4", samples * 8), 4));
            instructions.Add(new IrLoad("f2", new IrAddress("r4", samples * 8 + 4), 4));
            foreach (var op in new[] { "PPC_Fadds", "PPC_Fsubs", "PPC_Fmuls", "PPC_Fdivs" })
                instructions.Add(new IrCall("f1", op, [F(1), F(2)]));
            bool absolute = destination == "r4";
            if (absolute) instructions.Add(new IrAssign("r4", IrValue.Imm(0x80502000)));
            for (int i = 0; i < count; i++)
                instructions.Add(new IrStore(new IrAddress(destination, 16 + i * 4), F(1), 4));
            if (group) instructions.Add(new IrStore(new IrAddress("r3", 104), IrValue.Imm(2), 1));
            // writing the absolute base as well as two fprs needs a context result.
            yield return new($"native-{destination}-{count}-{samples}-{group}", Sampled(samples, instructions),
                StateFree: !absolute);
        }

        // the scalar fallback of a rejected pair cannot exercise a valid host pointer.
        // resolve just one word so the same native write can execute on its own.
        foreach (int samples in new[] { 0, 24 })
        {
            // the sample loads automatically acquire guest_range_0 for reads.
            var output = samples == 0 ? "guest_range_0" : "guest_range_1";
            yield return new($"single-native-range-{samples}", Sampled(samples, [
                new IrLoad("f1", new IrAddress("r4", samples * 8), 4),
                new IrCall("f1", "PPC_Fadds", [F(1), F(1)]),
                new IrResolveGuestMemoryRange(output, R(3), 16, 4, false, true),
                new IrResolvedStore(output, new IrAddress("r3", 16), 0, F(1), 4)
            ]));
        }
    }

    // scalar samples remain live across the operation and are then accumulated in the result.
    private static IrInstruction[] Sampled(int samples, IEnumerable<IrInstruction> operations)
    {
        var instructions = new List<IrInstruction>();
        for (int i = 0; i < samples; i++)
        {
            instructions.Add(new IrLoad("f1", new IrAddress("r4", i * 8), 8));
            instructions.Add(new IrAssign($"sample{i}", F(1)));
        }
        instructions.AddRange(operations);
        for (int i = 0; i < samples; i++)
            instructions.Add(new IrBinary("f1", F(1), IrValue.Register($"sample{i}"), "add"));
        return instructions.ToArray();
    }

    private static IEnumerable<(string Family, IrInstruction[] Ops)> Arithmetic()
    {
        yield return ("double", [
            new IrBinary("f1", F(1), F(2), "add"),
            new IrBinary("f1", F(1), F(3), "sub"),
            new IrBinary("f1", F(1), F(2), "mul"),
            new IrBinary("f1", F(1), F(3), "fdiv"),
            new IrBinary("f1", F(1), IrValue.Imm(0), "fabs"),
            new IrBinary("f1", F(1), IrValue.Imm(0), "fneg")]);
        yield return ("single", Binary("Fadds", "Fsubs", "Fmuls", "Fdivs"));
        yield return ("paired", Binary("PsAdd", "PsMul", "PsSub", "PsDiv"));
        yield return ("merge", Binary("PsMerge01", "PsMerge10", "PsMerge00", "PsMerge11"));
        yield return ("fused", Ternary("Fmadds", "Fmsubs", "Fnmadds", "Fnmsubs"));
        yield return ("paired-fused", Ternary("PsMadd", "PsMsub", "PsNmadd", "PsNmsub"));
        yield return ("paired-sign", [
            new IrCall("f1", "PPC_PsAbs", [F(1)]),
            new IrCall("f1", "PPC_PsNeg", [F(1)]),
            new IrCall("f1", "PPC_PsSel", [F(1), F(2), F(3)])]);

        static IrInstruction[] Binary(params string[] ops) =>
            ops.Select((op, i) => new IrCall("f1", "PPC_" + op, [F(1), F(2 + i % 2)])).ToArray();
        static IrInstruction[] Ternary(params string[] ops) =>
            ops.Select(op => new IrCall("f1", "PPC_" + op, [F(1), F(2), F(3)])).ToArray();
    }
}
