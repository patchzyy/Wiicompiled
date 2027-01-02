using Translator.Core.Ir;
using Translator.Core.Translation;
using static Translator.Core.Ir.IrValue;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenIntegerCases
{
    private static IrValue R(int index) => Register($"r{index}");

    internal static IEnumerable<Plan> Plans()
    {
        uint pc = 0x80A00000;
        foreach (var (exercise, live, jump) in Stores().Concat(Branches()).Concat(Standalone()))
        {
            yield return new Plan(pc, exercise, live, jump);
            pc += 0x200;
        }
    }

    // keep several short-lived values across an older input. the xor consumes every rotation.
    private static IEnumerable<IrInstruction> Mix(int register, int count)
    {
        for (int i = 0; i < count; i++)
            yield return new IrBinary($"rotation{i}", R(register), Imm(3 + 4 * i), "rotl");
        for (int i = 0; i < count; i++)
            yield return new IrBinary($"r{register}", R(register), Register($"rotation{i}"), "xor");
    }

    private sealed record Calculation(string Name, IrInstruction[] Ops, int Width = 4);

    private static IEnumerable<Calculation> Calculations()
    {
        foreach (string op in new[] { "add", "sub", "and", "or", "xor", "mul", "ppc_slw", "ppc_srw" })
            yield return new(op, [new IrBinary("r7", R(4), R(5), op)]);
        foreach (string op in new[] { "add", "and", "or", "xor", "mul" })
            yield return new(op + "-imm", [new IrBinary("r7", R(4), Imm(37), op)]);

        // the decimal spelling of the sign bit promotes the expression before the word truncation.
        foreach (string op in new[] { "add", "and", "or", "xor" })
            yield return new(op + "-sign", [new IrBinary("r7", R(4), Imm(int.MinValue), op)]);
        foreach (string op in new[] { "rotl", "shl", "shr", "sar" })
            yield return new(op, [new IrBinary("r7", R(4), Imm(11), op)]);
        foreach (int bits in new[] { 8, 16 })
            yield return new($"extend-{bits}", [new IrBinary("r7", R(4), Imm(bits), "sext")]);
        yield return new("not", [new IrBinary("r7", R(4), Imm(0), "not")]);
        yield return new("leading", [new IrCall("r7", "PPC_Cntlzw", [R(4)])]);

        foreach (string op in new[] { "mulhw", "mulhwu" })
        {
            yield return new(op, [new IrBinary("r7", R(4), R(5), op)]);
            yield return new(op + "-imm", [new IrBinary("r7", R(4), Imm(13), op)]);
        }

        yield return new("scale-high", [new IrBinary("r7", R(4), Imm(8), "mulhwu")]);
        yield return new("high-mask", [new IrBinary("r7", R(4), Imm(0xFFFF0000u), "and")]);

        foreach (var (name, left, right) in new[] { ("subfc", R(4), R(5)), ("subfc-imm", R(4), Imm(7)),
                     ("subfic", Imm(7), R(4)) })
            yield return new(name, [
                new IrBinary("r7", left, right, "sub"),
                new IrCall("xer", "PPC_UpdateCarrySub", [left, right])]);
        foreach (var right in new[] { R(5), Imm(7) })
            yield return new("addc-" + right.Kind, [
                new IrBinary("r7", R(4), right, "add"),
                new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), right, Imm(0)])]);
        yield return new("adde", [
            new IrCall("carry", "PPC_GetCarry", []),
            new IrBinary("r7", R(4), R(5), "add"),
            new IrBinary("r7", R(7), Register("carry"), "add"),
            new IrCall("xer", "PPC_UpdateCarryAdd", [R(4), R(5), Register("carry")])]);
        yield return new("record", [
            new IrBinary("r7", R(4), R(5), "and"),
            new IrSetCrField(0, R(7), Imm(0), false)]);
        foreach (int size in new[] { 1, 2 })
            yield return new($"narrow-{size}", [new IrAssign("r7", R(4))], size);
    }

    private static IEnumerable<(Exercise, int, bool)> Stores()
    {
        foreach (var calculation in Calculations())
        foreach (bool shared in new[] { false, true })
        {
            // writing the link through a different base gives the checked copy an independent path.
            var link = new IrStore(new IrAddress(shared ? "r3" : "r5", 8), R(3), 4);
            var result = new IrStore(new IrAddress("r3", 16), R(7), calculation.Width);
            string name = calculation.Name + (shared ? "-group" : "-single");
            var direct = new Exercise(name, [link, .. calculation.Ops, result]);
            yield return (direct, 0, false);
            yield return (direct, 10, false);
            yield return (direct with { StateFree = false }, 24, false);
            yield return (direct with { Name = name + "-early", BeforePressure = true, StateFree = false }, 24, false);

            var delayed = new Exercise(name + "-delayed", [.. Mix(6, 6), .. direct.Ops]);
            yield return (delayed, 0, false);
            yield return (delayed with { StateFree = false }, 24, false);

            // leave the pointer live across the reduction, with the result still in use at its end.
            yield return (new Exercise(name + "-mixed", [link, .. calculation.Ops, .. Mix(7, 5), result]), 0, false);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Branches()
    {
        foreach (bool unsigned in new[] { false, true })
        foreach (var right in new[] { R(5), Imm(7) })
        foreach (string condition in new[] { "beq", "bne", "blt", "bge", "bgt", "ble" })
        {
            var name = $"{condition}-{(unsigned ? "unsigned" : "signed")}-{right.Kind}";
            var compare = new IrSetCrField(0, R(4), right, unsigned);
            var branch = new Exercise(name, [compare], Condition: condition);
            // freshly extracted bytes need only survive until the branch.
            IrBinary Byte(string dest, IrValue value) =>
                unsigned ? new(dest, value, Imm(255), "and") : new(dest, value, Imm(8), "sext");
            var bytes = new List<IrInstruction> { Byte("leftByte", R(4)) };
            if (right.Constant is null) bytes.Add(Byte("rightByte", right));
            var limit = right.Constant is null ? Register("rightByte") : right;
            bytes.Add(compare with { Left = Register("leftByte"), Right = limit });
            yield return (branch with { Name = name + "-byte", Ops = bytes.ToArray() }, 10, false);

            var delayed = branch with { Name = name + "-delayed", Ops = [.. Mix(6, 6), compare], StateFree = false };
            yield return (delayed, 0, false);
            yield return (delayed, 24, false);
            if (unsigned && right.Constant.HasValue && condition == "bge")
                yield return (branch, 24, true);

            // a live cr0 needs the other comparison on the edge that didn't decide the full field.
            if (condition is not ("blt" or "bgt")) continue;
            var preserve = branch with { Name = name + "-live", PreserveCr = true, StateFree = false };
            var held = delayed with { Name = name + "-live-delayed", PreserveCr = true };
            foreach (int live in new[] { 0, 10, 24 })
                yield return (preserve, live, false);
            yield return (held, 0, false);
            yield return (held, 24, false);
        }

        foreach (string condition in new[] { "beq", "bne" })
        {
            var bits = new Exercise("incoming-" + condition, [], Condition: condition);
            yield return (bits, 0, false);
            yield return (bits, 4, false);
            var held = bits with { Name = bits.Name + "-delayed", Ops = [.. Mix(6, 6)] };
            yield return (held, 0, false);
            yield return (held with { StateFree = false }, 24, false);
            yield return (held, 0, true);
            yield return (held, 24, true);
        }
    }

    private static IEnumerable<(Exercise, int, bool)> Standalone()
    {
        foreach (var calculation in Calculations().Where(e => e.Name is "add" or "add-imm" or "sub" or "not" or
                     "rotl" or "mulhw" or "mulhwu" or "ppc_slw" or "xor-sign" or "record" or "subfc" or "subfc-imm"))
        {
            var exercise = new Exercise(calculation.Name, calculation.Ops);
            var held = exercise with { Name = exercise.Name + "-held", Ops = [.. Mix(6, 6), .. exercise.Ops] };
            foreach (int live in new[] { 0, 24 })
            {
                yield return (exercise, live, true);
                yield return (held, live, true);
            }
        }

        var fields = new Exercise("fields", [
            new IrSetCrField(1, R(4), R(5), false),
            new IrSetCrField(2, R(4), R(5), true),
            new IrSetCrField(3, R(4), Imm(128), true)]);
        foreach (var exercise in new[] { fields, fields with { Name = "fields-held", Ops = [.. Mix(6, 6), .. fields.Ops] } })
        {
            yield return (exercise, 0, false);
            yield return (exercise, 10, false);
            yield return (exercise with { StateFree = false }, 24, false);
            yield return (exercise with { Name = exercise.Name + "-early", BeforePressure = true, StateFree = false }, 24, false);
            yield return (exercise, 0, true);
            yield return (exercise, 24, true);
        }

        foreach (var count in new[] { Imm(5), R(5) })
        {
            var rotate = new Exercise("rotate-" + count.Kind, [new IrBinary("r7", R(4), count, "rotl")]);
            var shift = new Exercise("carry-shift-" + count.Kind, [
                new IrCall("xer", "PPC_UpdateCarryShiftRight", [R(4), count]),
                new IrBinary("r7", R(4), count, count.Constant.HasValue ? "sar" : "ppc_sraw")]);
            foreach (var exercise in new[] { rotate, shift })
            {
                yield return (exercise, 0, false);
                yield return (exercise, 10, false);
                var held = exercise with { Name = exercise.Name + "-held", Ops = [.. Mix(6, 6), .. exercise.Ops] };
                yield return (held, 0, false);
            }
        }
    }
}

[Collection(nameof(GuestSaveRestoreThunkOverride))]
public sealed class FastgenIntegerCasesTests
{
    private static string Lower(string name, int live)
    {
        var plan = FastgenIntegerCases.Plans().Single(p => p.Exercise.Name == name && p.Live == live && !p.Jump);
        var translator = new FunctionTranslator(TranslatorCppTestHarness.CreateImage((plan.Address, 0x4E800020u)));
        var bodies = Translate(translator, new TranslationOptions(EnableLeafInlining: false), plan).ToArray();
        return bodies[0].Code;
    }

    [Theory]
    [InlineData("blt-signed-register", "int32_t", "r5", ">", "4u", "8u")]
    [InlineData("bgt-unsigned-const", "uint32_t", "7", "<", "8u", "4u")]
    public void LiveComparisonsPublishBothEdges(string name, string type, string right, string op,
        string alternate, string fixedBits)
    {
        var live = Lower(name + "-live-delayed", 24);
        var test = $"static_cast<{type}>(r4) {op} static_cast<{type}>({right})";
        Assert.Contains($"SetCRResident(cr, xer, 0, {test} ? {alternate} : 2u);", live);
        Assert.Contains($"SetCRResident(cr, xer, 0, {fixedBits});", live);

        var replaced = Lower(name + "-delayed", 24);
        Assert.DoesNotContain(test + " ?", replaced);
        Assert.Contains("SetCRResident(cr, xer, 0, static_cast<int32_t>(r3), static_cast<int32_t>(0));", replaced);
    }

    [Theory]
    [InlineData("group", "r3")]
    [InlineData("single", "r5")]
    public void CheckedStoresSurroundTheHighProduct(string mode, string linkBase)
    {
        var code = Lower("mulhw-" + mode, 10);
        int link = code.IndexOf($"FlatWrite32D<8>({linkBase}, r3);", StringComparison.Ordinal);
        int product = code.IndexOf("static_cast<int64_t>(static_cast<int32_t>(r4)) *", StringComparison.Ordinal);
        int result = code.IndexOf("FlatWrite32D<16>(r3, r7);", StringComparison.Ordinal);
        Assert.True(link >= 0 && product > link && result > product);
    }

    [Fact]
    public void DelayedBranchConsumesAllRotationsBeforeComparing()
    {
        var plan = FastgenIntegerCases.Plans().Single(p => p.Exercise.Name == "bge-unsigned-register-delayed" &&
            p.Live == 0);
        var ops = plan.Exercise.Ops;
        var rotations = ops.OfType<IrBinary>().Where(b => b.Op == "rotl").ToArray();
        Assert.Equal(6, rotations.Length);
        Assert.Equal(rotations.Select(b => b.Destination),
            ops.OfType<IrBinary>().Where(b => b.Op == "xor").Select(b => b.Right.RegisterName!));
        var compare = Assert.IsType<IrSetCrField>(ops[^1]);
        Assert.True(compare.IsUnsigned);
        Assert.Equal("r4", compare.Left.RegisterName);
        Assert.Equal("r5", compare.Right.RegisterName);
    }
}
