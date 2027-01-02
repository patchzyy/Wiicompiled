using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

// canonical post-lift programs. the public entry, the explicit-register clone and its caller
// are all translated, so a clone that nobody enters still fails the complete exam.
internal static class FastgenPressureCorpus
{
    internal const uint Start = 0x80600000;
    private const uint SaveJump = 0x80004040;
    private const uint Stride = 0x200;
    internal sealed record Exercise(string Name, IrInstruction[] Ops, bool StateFree = true, string? Condition = null,
        bool BeforePressure = false, bool PreserveCr = false, bool CallerOverwritesR3 = false,
        uint? LrContinuationTarget = null, IrInstruction[]? BeforeJump = null,
        IReadOnlyList<IrBasicBlock>? Blocks = null);
    internal sealed record Plan(uint Address, Exercise Exercise, int Live, bool Jump)
    {
        public bool StateFree => Exercise.StateFree && !Jump;
        public uint Caller => Address + Stride / 2;
    }

    internal static IEnumerable<Plan> Plans()
    {
        return Sweep(Start, FastgenPressureExercises.All(), [0, 10, 24])
            .Concat(Sweep(0x80700000, FastgenTransferExercises.All(), [0, 5, 10, 24], early: true))
            .Concat(Sweep(0x80800000, FastgenOperandExercises.StackWords(), [0, 10, 24], early: true))
            .Concat(Sweep(0x80810000, FastgenOperandExercises.Carry(), [0, 4, 10, 24], early: true))
            .Concat(Sweep(0x80820000, FastgenOperandExercises.Floating([0, 15, 32]), [0, 10]))
            .Concat(IndividualChecks())
            .Concat(Sweep(0x80860000, FastgenOperandExercises.Floating([8, 12])
                .Concat(FastgenOperandExercises.NativeSingles()), [0]));
    }

    private static IEnumerable<Plan> IndividualChecks()
    {
        uint pc = 0x80840000;
        foreach (var (exercise, live, jump) in FastgenTransferExercises.IndividualChecks())
        {
            yield return new Plan(pc, exercise, live, jump);
            pc += Stride;
        }
    }

    private static IEnumerable<Plan> Sweep(uint pc, IEnumerable<Exercise> exercises, int[] counts, bool early = false)
    {
        foreach (var exercise in exercises)
        foreach (var live in counts)
        {
            if (exercise.BeforePressure && live != 24) continue;
            yield return new Plan(pc, exercise, live, false);
            pc += Stride;
            if (early && live == 24)
            {
                yield return new Plan(pc, exercise with { Name = exercise.Name + "-early", BeforePressure = true }, live, false);
                pc += Stride;
            }
            if (live is not (0 or 24)) continue;
            yield return new Plan(pc, exercise, live, true);
            pc += Stride;
        }
    }

    internal static IrFunction Function(Plan plan)
    {
        if (plan.Exercise.Blocks is { } body)
        {
            // explicit control flow already contains its own register pressure
            Assert.False(plan.Jump);
            Assert.Equal(0, plan.Live);
            Assert.Empty(plan.Exercise.Ops);
            Assert.Null(plan.Exercise.Condition);
            return FunctionAt(plan.Address, body);
        }
        var instructions = new List<IrInstruction>();
        if (plan.Jump)
        {
            if (plan.Exercise.BeforeJump is { } saves) instructions.AddRange(saves);
            instructions.Add(new IrAssign("lr", IrValue.Imm(plan.Address + 4)));
            instructions.Add(new IrCall("", $"func_{SaveJump:X8}", []));
        }
        // a store before the reduction has free registers in the same large frame.
        if (plan.Exercise.BeforePressure) instructions.AddRange(plan.Exercise.Ops);
        // different odd factors prevent reuse.
        for (int i = 0; i < plan.Live; i++)
            instructions.Add(new IrBinary($"product{i}", IrValue.Register("r6"), IrValue.Imm(3 + 2 * i), "mul"));
        if (!plan.Exercise.BeforePressure) instructions.AddRange(plan.Exercise.Ops);
        var blocks = new List<IrBasicBlock>();
        if (plan.Exercise.Condition is { } condition)
        {
            instructions.Add(new IrBranch(condition, "taken", "other"));
            blocks.Add(new IrBasicBlock("entry", instructions));
            blocks.Add(new IrBasicBlock("other", [new IrAssign("r3", IrValue.Imm(2)), new IrJump("finish")]));
            blocks.Add(new IrBasicBlock("taken", [new IrAssign("r3", IrValue.Imm(7)), new IrJump("finish")]));
            // overwriting the field lets the branch consume the operands directly.
            instructions = plan.Exercise.PreserveCr
                ? []
                : [new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false)];
        }
        for (int i = 0; i < plan.Live; i++)
            instructions.Add(new IrBinary("r6", IrValue.Register("r6"), IrValue.Register($"product{i}"), "xor"));
        instructions.Add(new IrReturn(null));
        blocks.Add(new IrBasicBlock(blocks.Count == 0 ? "entry" : "finish", instructions));
        return FunctionAt(plan.Address, blocks);
    }

    private static IrFunction FunctionAt(uint pc, IReadOnlyList<IrBasicBlock> blocks)
    {
        var function = new IrFunction($"func_{pc:X8}", "entry", blocks);
        return new SsaTransformer().Convert(function).Function;
    }

    public static IEnumerable<(uint Address, string Code)> Emit(FunctionTranslator translator, TranslationOptions options)
    {
        foreach (var plan in Plans())
        foreach (var body in Translate(translator, options, plan))
            yield return body;
    }

    internal static IEnumerable<(uint Address, string Code)> Translate(
        FunctionTranslator translator, TranslationOptions options, Plan plan,
        Dictionary<uint, GuestStateFreeEmissionFacts>? region = null)
    {
        var function = Function(plan);
        var pc = plan.Address;
        var context = $"{pc:X8} {plan.Exercise.Name}, live={plan.Live}, jump={plan.Jump}";
        if (!plan.StateFree)
        {
            if (plan.Exercise.LrContinuationTarget is { } target)
                options = options with { LrContinuationCallTargets = new HashSet<uint> { target } };
            var result = translator.LowerCanonical(pc, function, options);
            Assert.True(result.Metrics.UnsupportedInstructionCount == 0, context);
            if (plan.Jump) Assert.Contains("jump_frame.Mark(ctx)", result.CxxCode);
            yield return (pc, result.CxxCode);
            yield break;
        }

        var local = GuestAbiContractAnalyzer.Analyze(function);
        var contracts = new Dictionary<uint, GuestAbiContract>();
        var symbols = new Dictionary<uint, string>();
        if (region is not null && local.DirectCallTargets.Count != 0)
        {
            // descendants must already have an emitted interface, including narrowed masks.
            foreach (var target in local.DirectCallTargets)
            {
                if (!region.TryGetValue(target, out var callee))
                    throw new InvalidOperationException($"{context} missing callee {target:X8}");
                contracts.Add(target, callee.Contract);
                symbols.Add(target, callee.Symbol);
            }
            local = GuestAbiContractAnalyzer.Analyze(function, contracts);
        }
        var planned = CxxLinearCodeGenerator.WithLeafCallFacts(function, local);
        Assert.True(!planned.HasFullSynchronizationFence && CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(planned), context);
        var symbol = function.Name + "_statefree";
        contracts.Add(pc, planned);
        symbols.Add(pc, symbol);
        var signatures = new Dictionary<uint, GuestAbiContract>(contracts);
        if (plan.Exercise.CallerOverwritesR3)
        {
            // specialize the clone only. its sole caller replaces r3 before reading it.
            Assert.NotEqual(0u, planned.GprPossibleWriteMask & (1u << 3));
            signatures[pc] = planned with { GprPossibleWriteMask = planned.GprPossibleWriteMask & ~(1u << 3) };
        }
        var callOptions = options with
        {
            GuestAbiContracts = contracts,
            StateFreeAbiContracts = signatures,
            StateFreeCallSymbols = symbols
        };
        var leaf = translator.LowerCanonical(pc, function, callOptions with { EmitStateFreeLeafVariant = true });
        var abi = Assert.IsType<GuestStateFreeEmissionFacts>(leaf.Emission?.StateFree);
        Assert.Equal(symbol, abi.Symbol);
        Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(abi.Contract), context);
        Assert.Equal(0, leaf.Metrics.UnsupportedInstructionCount);
        region?.Add(pc, abi);
        yield return (pc, leaf.CxxCode);

        // use the exact interface the translator emitted, including narrowed input masks.
        signatures[pc] = abi.Contract;
        var body = new List<IrInstruction> { new IrCall("", function.Name, []) };
        if (plan.Exercise.CallerOverwritesR3) body.Add(new IrAssign("r3", IrValue.Imm(7)));
        body.Add(new IrReturn(null));
        var caller = FunctionAt(plan.Caller, [new IrBasicBlock("entry", body)]);
        var call = translator.LowerCanonical(plan.Caller, caller, callOptions);
        Assert.Equal(0, call.Metrics.UnsupportedInstructionCount);
        Assert.True(call.CxxCode.Contains("    " + symbol + "(", StringComparison.Ordinal) ||
                    call.CxxCode.Contains(" = " + symbol + "(", StringComparison.Ordinal), context + " has no clone call");
        yield return (plan.Caller, call.CxxCode);
    }
}
