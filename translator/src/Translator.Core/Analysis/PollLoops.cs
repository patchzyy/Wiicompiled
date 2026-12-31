using System;
using System.Collections.Concurrent;
using System.Collections.Frozen;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;

namespace Translator.Core.Analysis;

/// <summary>
/// Finds loops that carry nothing from one iteration to the next. Nothing inside them can end them, so
/// they wait for an interrupt or another thread. Their back edge gets a call that lets the runtime
/// deliver those. So does that of loops without an exit, and of loops that work until a flag in memory
/// changes: a thread that never sleeps in one would keep every other thread from running.
/// </summary>
public sealed class PollLoops
{
    public const string ServiceHelper = "OS_HLE_ServicePollLoop";

    // ordered, so the effect of several instructions is their maximum
    private enum Effect { None, ReadsClock, Harmful }

    private sealed record KnownCallee(uint GprReads = 0, Effect Effect = Effect.None);

    // functions with effects that a waiting loop may still repeat
    private static readonly Dictionary<string, KnownCallee> KnownCallees = new(StringComparer.Ordinal)
    {
        ["OSDisableInterrupts"] = new(),
        ["OSEnableInterrupts"] = new(),
        ["OSRestoreInterrupts"] = new(GprReads: 1u << 3),
        ["OSGetTime"] = new(Effect: Effect.ReadsClock),
        ["__OSGetSystemTime"] = new(Effect: Effect.ReadsClock),
        // the break point the gpu stands at moves in an interrupt
        ["GXReadDrawSync"] = new(Effect: Effect.ReadsClock),
        ["OSYieldThread"] = new(),
        ["OSWakeupThread"] = new(GprReads: 1u << 3),
        ["PPCSync"] = new(),
        ["VIGetRetraceCount"] = new(),
        ["VIGetNextField"] = new()
    };

    private static readonly FrozenSet<string> HarmlessHelpers = new[]
    {
        "PPC_Cntlzw", "PPC_GetCarry", "PPC_UpdateCarryAdd", "PPC_UpdateCarrySub", "PPC_UpdateCarryShiftRight",
        "PPC_CrLogical", "PPC_CrSetBit", "PPC_Mcrf", "PPC_Fcmp", "PPC_ReadSpr",
        "PPC_LoadHalfwordByteReverse", "PPC_LoadWordByteReverse",
        "PPC_Fadds", "PPC_Fsubs", "PPC_Fmuls", "PPC_Fdivs"
    }.ToFrozenSet(StringComparer.OrdinalIgnoreCase);

    // what a call may change under the EABI: r0, r3-r12, f0-f13, CR0, CR1, CR5-CR7, XER, CTR, LR, FPSCR
    private static readonly GuestStateMask Volatile =
        new(0x00001FF9u, 0x00003FFFu, 0xE3, Xer: true, Ctr: true, Lr: true, Fpscr: true, Gqr: 0, Hid: 0);

    private readonly IReadOnlyDictionary<uint, IrFunction> _functions;
    private readonly Func<uint, bool> _isNative;
    private readonly ConcurrentDictionary<uint, Effect> _callEffects = new();
    // of the callees that are not harmful
    private readonly ConcurrentDictionary<uint, GuestAbiContract> _contracts = new();

    /// <param name="isNative">Addresses whose guest body is not what runs.</param>
    /// <param name="addressesOf">Addresses of a symbol in the game's function map.</param>
    public PollLoops(
        IReadOnlyDictionary<uint, IrFunction> functions,
        Func<uint, bool> isNative,
        Func<string, IReadOnlyList<uint>> addressesOf)
    {
        _functions = functions;
        _isNative = isNative;
        foreach (var (name, callee) in KnownCallees)
        {
            foreach (var address in addressesOf(name))
            {
                _callEffects[address] = callee.Effect;
                _contracts[address] = AsCompilerSees(new GuestAbiContract(
                    callee.GprReads, 0, 0, 0, 0, 0, 0, 0, false, false, false, false, false, false,
                    GuestCallBoundaryFlags.None, Array.Empty<uint>()));
            }
        }
    }

    /// <summary>
    /// The function with a service call on the back edge of each of its poll loops, or null when it has
    /// none. Safe to call from several threads.
    /// </summary>
    public IrFunction? AddServiceCalls(uint address, out int loopCount)
    {
        loopCount = 0;
        if (_isNative(address)) return null;

        var function = _functions[address];
        var cfg = IrCfg.Build(function);
        var blockEffects = new Dictionary<string, Effect>(StringComparer.Ordinal);
        Effect EffectOf(string label)
        {
            if (!blockEffects.TryGetValue(label, out var effect))
                blockEffects[label] = effect = InstructionsEffect(cfg.Blocks[label].Instructions, new HashSet<uint> { address });
            return effect;
        }

        var services = new Dictionary<(string From, string To), bool>();
        var worksUntilFlag = new Dictionary<string, bool>(StringComparer.Ordinal);
        var trapped = TrappedBlocks(cfg);
        foreach (var latch in function.Blocks)
        {
            if (latch.Instructions.LastOrDefault() is IrJumpTable) continue;
            foreach (var header in cfg.Successors(latch.Label).Distinct())
            {
                var mayIdle = false;
                var polls = LoopBody(cfg, latch.Label, header, EffectOf, out var effect) is { } labels &&
                            OnlyPolls(function, header, labels, out mayIdle);
                if (!polls)
                {
                    if (effect != Effect.Harmful) continue;
                    var closed = trapped.Contains(latch.Label) && NeverExits(cfg, latch.Label, header);
                    if (!closed && LoopBody(cfg, latch.Label, header, static _ => Effect.None, out _) != null &&
                        !worksUntilFlag.TryGetValue(header, out closed))
                        worksUntilFlag[header] = closed = WorksUntilFlag(cfg, header);
                    if (!closed)
                    {
                        if (!RetriesCall(cfg, latch, header)) continue;
                        // a different state of the same worker may keep taking another continue
                        foreach (var from in cfg.Predecessors(header))
                        {
                            if (from != latch.Label && cfg.Blocks[from].Instructions.LastOrDefault() is not IrJumpTable &&
                                LoopBody(cfg, from, header, static _ => Effect.None, out _) != null)
                                services.TryAdd((from, header), false);
                        }
                    }
                }

                services[(latch.Label, header)] = polls && mayIdle && effect != Effect.ReadsClock;
            }
        }

        loopCount = services.Count;
        if (loopCount == 0) return null;
        var result = function;
        foreach (var ((from, to), idles) in services)
            result = InsertOnEdge(result, from, to,
                new IrCall(string.Empty, ServiceHelper, [IrValue.Imm(idles ? 1 : 0)]));
        return result;
    }

    /// <summary>
    /// The blocks of the edge's natural loop, or null when the edge closes no loop or the loop does something
    /// that its next iteration or anyone else can see.
    /// </summary>
    private static HashSet<string>? LoopBody(
        IrCfg cfg, string latch, string header, Func<string, Effect> effectOf, out Effect effect)
    {
        effect = effectOf(header);
        if (effect == Effect.Harmful) return null;

        var body = new HashSet<string>(StringComparer.Ordinal) { header };
        var pending = new Stack<string>([latch]);
        while (pending.TryPop(out var label))
        {
            if (!body.Add(label)) continue;
            var predecessors = cfg.Predecessors(label);
            // reached from outside without passing the header
            if (predecessors.Count == 0 || label.Equals(cfg.Entry, StringComparison.OrdinalIgnoreCase)) return null;
            effect = Max(effect, effectOf(label));
            if (effect == Effect.Harmful) return null;
            foreach (var predecessor in predecessors) pending.Push(predecessor);
        }

        return body;
    }

    // a worker can retry a failed call on the same object until another thread runs.
    // the callee may do work, so the retry must never sleep.
    private bool RetriesCall(IrCfg cfg, IrBasicBlock latch, string header)
    {
        if (latch.Instructions.LastOrDefault() is not IrBranch { Condition: "beq" } branch ||
            branch.TrueLabel != header) return false;

        // the branch may have been split off from the compare
        IEnumerable<IrInstruction> tail = latch.Instructions;
        if (header != latch.Label && cfg.Predecessors(latch.Label) is [var from] &&
            cfg.Successors(from).Count == 1)
            tail = cfg.Blocks[from].Instructions.Concat(tail);

        var ops = tail.Where(static op => op is not (IrTracePpc or IrComment or IrPhi)).ToArray();
        if (ops is not [.., IrCall call, IrSetCrField { Left.RegisterName: { } result, Right.Constant: 0 } test, _] ||
            IrRegisterDataFlow.BaseName(result) != "r3" ||
            IrRegisterDataFlow.BaseName(branch.ConditionRegister) != $"cr{test.FieldIndex}" ||
            !GuestTargetParser.TryParseAddress(call.Target, out var target) || _isNative(target) ||
            !_functions.ContainsKey(target)) return false;

        // require a fresh first argument from outside the loop, even across a switch
        for (var i = ops.Length - 4; i >= 0; --i)
        {
            if (ops[i] is IrCall or IrIndirectCall) return false;
            if (!IrRegisterDataFlow.Definitions(ops[i]).Any(static r => IrRegisterDataFlow.BaseName(r) == "r3"))
                continue;
            if (ops[i] is not (IrAssign or IrBinary { Op: "add", Right.Constant: not null })) return false;
            var source = IrRegisterDataFlow.Uses(ops[i]).SingleOrDefault();
            if (source == null || LoopBody(cfg, latch.Label, header, static _ => Effect.None, out _) is not { } loop)
                return false;
            return !loop.SelectMany(label => cfg.Blocks[label].Instructions)
                .SelectMany(IrRegisterDataFlow.Definitions).Contains(source);
        }
        return false;
    }

    /// <summary>
    /// Whether the loop makes calls until memory it does not write itself has another value, like the main
    /// function of a worker thread that another thread tells to stop.
    /// </summary>
    private static bool WorksUntilFlag(IrCfg cfg, string header)
    {
        var body = WholeLoop(cfg, header);
        var instructions = body.SelectMany(label => cfg.Blocks[label].Instructions).ToArray();
        if (!instructions.Any(static op => op is IrIndirectCall ||
                op is IrCall call && GuestTargetParser.TryParseAddress(call.Target, out _))) return false;

        var pending = new Stack<string>();
        foreach (var label in body)
        {
            if (cfg.Successors(label).All(body.Contains) && cfg.Successors(label).Count != 0) continue;
            if (cfg.Blocks[label].Instructions.LastOrDefault() is not IrBranch branch ||
                CompareOf(cfg, label, branch) is not { } compare) return false;
            foreach (var register in IrRegisterDataFlow.Uses(compare)) pending.Push(register);
        }

        var definitions = new Dictionary<string, IrInstruction>(StringComparer.Ordinal);
        foreach (var op in instructions)
            foreach (var register in IrRegisterDataFlow.Definitions(op)) definitions[register] = op;
        var stores = instructions.OfType<IrStore>().Select(static store => store.Address).ToHashSet();
        var seen = new HashSet<string>(StringComparer.Ordinal);
        var readsFlag = false;
        while (pending.TryPop(out var register))
        {
            if (register == "xer" || !seen.Add(register)) continue;
            if (!definitions.TryGetValue(register, out var definition))
            {
                // set before the loop, unless a call in it left it behind
                if (IsVolatile(register)) return false;
                continue;
            }
            if (definition is IrLoad load)
            {
                if (IsStackSlot(load.Address) || stores.Contains(load.Address)) return false;
                readsFlag = true;
            }
            else if (definition is not (IrAssign or IrBinary) &&
                     !(definition is IrCall helper && HarmlessHelpers.Contains(helper.Target)))
            {
                return false;
            }
            foreach (var source in IrRegisterDataFlow.Uses(definition)) pending.Push(source);
        }
        return readsFlag;
    }

    private static bool IsVolatile(string register) =>
        IrRegisterDataFlow.BaseName(register) is [('r' or 'f') and var kind, .. var number] && int.TryParse(number, out var index) &&
        ((kind == 'r' ? Volatile.Gpr : Volatile.Fpr) >> index & 1) != 0;

    /// <summary>The compare a branch tests, also when the block was split between them.</summary>
    private static IrSetCrField? CompareOf(IrCfg cfg, string label, IrBranch branch)
    {
        var field = IrRegisterDataFlow.BaseName(branch.ConditionRegister);
        for (var steps = 0; steps < 4; ++steps)
        {
            foreach (var op in cfg.Blocks[label].Instructions.Reverse())
            {
                if (op is IrSetCrField compare && $"cr{compare.FieldIndex}" == field) return compare;
                if (op is IrIndirectCall or IrCall { Destination: "" } ||
                    IrRegisterDataFlow.Definitions(op).Any(name => name.StartsWith("cr", StringComparison.Ordinal)))
                    return null;
            }
            if (cfg.Predecessors(label) is not [var from] || cfg.Successors(from).Count != 1) return null;
            label = from;
        }
        return null;
    }

    private bool OnlyPolls(IrFunction function, string header, HashSet<string> labels, out bool mayIdle)
    {
        var body = function.Blocks.Where(block => labels.Contains(block.Label)).ToArray();
        // a waiting loop may reset a register to a constant on every pass, but so may a small state
        // machine that ends by itself
        mayIdle = !CarriesRegister(function, body, header, constants: true);
        return !IsClockRead(body) && !CarriesStackSlot(function, body, header) &&
               (mayIdle || !CarriesRegister(function, body, header, constants: false));
    }

    /// <summary>The blocks from which no path leaves the function. Most functions have none.</summary>
    private static HashSet<string> TrappedBlocks(IrCfg cfg)
    {
        var trapped = cfg.Blocks.Keys.ToHashSet(StringComparer.OrdinalIgnoreCase);
        var pending = new Stack<string>(cfg.Blocks.Values.Where(MayLeave).Select(static block => block.Label));
        while (pending.TryPop(out var label))
        {
            if (!trapped.Remove(label)) continue;
            foreach (var predecessor in cfg.Predecessors(label)) pending.Push(predecessor);
        }

        return trapped;

        bool MayLeave(IrBasicBlock block) => block.Instructions.LastOrDefault() switch
        {
            IrBranch branch => !cfg.Blocks.ContainsKey(branch.TrueLabel) || !cfg.Blocks.ContainsKey(branch.FalseLabel),
            IrJumpTable => true, // its cases may be incomplete
            _ => cfg.Successors(block.Label).Count == 0
        };
    }

    /// <summary>Whether the edge closes a loop that no block of it leaves, whichever way it repeats.</summary>
    private static bool NeverExits(IrCfg cfg, string latch, string header)
    {
        if (LoopBody(cfg, latch, header, static _ => Effect.None, out _) == null) return false;
        var body = WholeLoop(cfg, header);
        return body.All(label => cfg.Successors(label).All(body.Contains));
    }

    /// <summary>The blocks of every natural loop with this header.</summary>
    private static HashSet<string> WholeLoop(IrCfg cfg, string header)
    {
        var body = new HashSet<string>(StringComparer.Ordinal);
        foreach (var from in cfg.Predecessors(header))
            body.UnionWith(LoopBody(cfg, from, header, static _ => Effect.None, out _) ?? []);
        return body;
    }

    // mftbu; mftb; mftbu again until both upper halves agree. it ends by itself.
    private static bool IsClockRead(IReadOnlyList<IrBasicBlock> body) =>
        body.Count == 1 && body[0].Instructions.Any(static instruction => instruction is IrCall { Target: "PPC_Mftbu" });

    /// <summary>Whether an iteration may read a register that an earlier one wrote.</summary>
    /// <param name="constants">Whether writing a constant counts.</param>
    private bool CarriesRegister(IrFunction function, IReadOnlyList<IrBasicBlock> body, string header, bool constants)
    {
        var writes = GuestStateMask.Empty;
        foreach (var instruction in body.SelectMany(static block => block.Instructions))
        {
            if (!constants && instruction is IrAssign { Value.Constant: not null }) continue;
            GuestAbiContractAnalyzer.Writes(instruction, _contracts, out var possible, out _);
            writes = writes.Union(possible);
        }

        // only the loop itself, what is read after it does not keep it going
        var reads = GuestStateLivenessAnalyzer.Analyze(
            new IrFunction(function.Name, header, body), _contracts, GuestStateMask.Empty).BlockLiveIn[header];
        // every compare counts as a read of XER.SO, and compilers keep nothing in XER or FPSCR across a loop
        return !(writes.Intersect(reads) with { Xer = false, Fpscr = false }).IsEmpty;
    }

    /// <summary>Whether an iteration may read a stack slot that an earlier one wrote.</summary>
    private static bool CarriesStackSlot(IrFunction function, IReadOnlyList<IrBasicBlock> body, string header)
    {
        var stores = body.SelectMany(static block => block.Instructions).OfType<IrStore>().ToArray();
        if (stores.Length == 0) return false;

        var stack = StackAddressFacts.Build(function);
        // the header runs before every other block on each iteration. a spill there
        // is available after an exit check, unlike a store on just one branch.
        var headerStores = body.Single(block => block.Label == header).Instructions.OfType<IrStore>()
            .Select(static store => (store.Address.Offset, store.SizeBytes)).ToHashSet();
        foreach (var block in body)
        {
            var written = new HashSet<(int Offset, int Size)>();
            foreach (var instruction in block.Instructions)
            {
                if (instruction is IrStore store)
                    written.Add((store.Address.Offset, store.SizeBytes));
                else if (instruction is IrLoad load && stack.TryResolve(load.Address, out var offset) &&
                         !written.Contains((offset, load.SizeBytes)) &&
                         (block.Label == header || !headerStores.Contains((offset, load.SizeBytes))) &&
                         stores.Any(other => other.Address.Offset < offset + load.SizeBytes &&
                                             offset < other.Address.Offset + other.SizeBytes))
                    return true;
            }
        }

        return false;
    }

    private Effect InstructionsEffect(IEnumerable<IrInstruction> instructions, HashSet<uint> active)
    {
        var effect = Effect.None;
        foreach (var instruction in instructions)
        {
            effect = Max(effect, InstructionEffect(instruction, active));
            if (effect == Effect.Harmful) break;
        }

        return effect;
    }

    private Effect InstructionEffect(IrInstruction instruction, HashSet<uint> active) => instruction switch
    {
        IrAssign or IrBinary or IrLoad or IrSetCrField or IrPhi or IrBranch or IrJump or IrReturn or
            IrComment or IrTracePpc => Effect.None,
        IrStore store when IsStackSlot(store.Address) => Effect.None,
        IrCall call when GuestTargetParser.TryParseAddress(call.Target, out var target) => CallEffect(target, active),
        IrCall { Target: "PPC_Mftb" or "PPC_Mftbu" } => Effect.ReadsClock,
        IrCall { Target: "PPC_ReadSpr", Arguments: [{ Constant: 268 or 269 }] } => Effect.ReadsClock,
        IrCall call when HarmlessHelpers.Contains(call.Target) => Effect.None,
        _ => Effect.Harmful
    };

    private Effect CallEffect(uint target, HashSet<uint> active)
    {
        if (_callEffects.TryGetValue(target, out var effect)) return effect;
        if (GuestAbiContractAnalyzer.TryGetInlineThunk(target, out _, out _)) return Effect.None;
        // recursion counts as harmful, whichever member of the cycle is looked at first
        if (_isNative(target) || !_functions.TryGetValue(target, out var function) || !active.Add(target))
            return Effect.Harmful;

        effect = InstructionsEffect(function.Blocks.SelectMany(static block => block.Instructions), active);
        active.Remove(target);
        if (effect != Effect.Harmful)
            _contracts[target] = AsCompilerSees(GuestAbiContractAnalyzer.Analyze(function, _contracts));
        _callEffects[target] = effect;
        return effect;
    }

    // a computed address keeps its register's name with a suffix, so only the version number is dropped
    private static bool IsStackSlot(IrAddress address) => RegisterNameUtils.StripNumericSuffix(address.Base) == "r1";

    private static Effect Max(Effect left, Effect right) => left > right ? left : right;

    /// <summary>
    /// The contract a compiler assumes at a call: volatile registers are lost and the others are kept.
    /// The callee may save CR and LR, that does not make them an input.
    /// </summary>
    private static GuestAbiContract AsCompilerSees(GuestAbiContract contract) => contract with
    {
        CrReadBeforeWriteMask = (byte)(contract.CrReadBeforeWriteMask & ~Volatile.Cr),
        ReadsXerBeforeWrite = false,
        ReadsCtrBeforeWrite = false,
        ReadsLrBeforeWrite = false,
        ReadsFpscrBeforeWrite = false,
        GprPossibleWriteMask = Volatile.Gpr,
        GprDefiniteWriteMask = Volatile.Gpr,
        FprPossibleWriteMask = Volatile.Fpr,
        FprDefiniteWriteMask = Volatile.Fpr,
        CrPossibleWriteMask = Volatile.Cr,
        CrDefiniteWriteMask = Volatile.Cr,
        MayWriteXer = true,
        DefinitelyWritesXer = true,
        MayWriteCtr = true,
        DefinitelyWritesCtr = true,
        MayWriteLr = true,
        DefinitelyWritesLr = true,
        MayWriteFpscr = true,
        DefinitelyWritesFpscr = true,
        GqrPossibleWriteMask = 0,
        GqrDefiniteWriteMask = 0,
        HidPossibleWriteMask = 0,
        HidDefiniteWriteMask = 0
    };

    private static IrFunction InsertOnEdge(IrFunction function, string from, string to, IrCall call)
    {
        static bool Is(string label, string other) => label.Equals(other, StringComparison.OrdinalIgnoreCase);

        var blocks = new List<IrBasicBlock>(function.Blocks.Count + 1);
        var latch = function.Blocks.First(block => Is(block.Label, from));
        if (latch.Instructions[^1] is not IrBranch branch)
        {
            // the header is the only successor, so the end of the block is the edge
            var instructions = latch.Instructions.ToList();
            instructions.Insert(instructions[^1] is IrJump ? instructions.Count - 1 : instructions.Count, call);
            return function with
            {
                Blocks = function.Blocks
                    .Select(block => ReferenceEquals(block, latch) ? block with { Instructions = instructions } : block)
                    .ToArray()
            };
        }

        var edgeLabel = $"poll_{from}_{to}";
        foreach (var block in function.Blocks)
        {
            var instructions = block.Instructions;
            if (Is(block.Label, to))
            {
                instructions = instructions.Select(instruction => instruction is IrPhi phi
                    ? phi with
                    {
                        Sources = phi.Sources.ToDictionary(
                            source => Is(source.Key, from) ? edgeLabel : source.Key, static source => source.Value)
                    }
                    : instruction).ToArray();
            }
            if (!ReferenceEquals(block, latch))
            {
                blocks.Add(block with { Instructions = instructions });
                continue;
            }

            blocks.Add(block with
            {
                Instructions = instructions.SkipLast(1).Append(branch with
                {
                    TrueLabel = Is(branch.TrueLabel, to) ? edgeLabel : branch.TrueLabel,
                    FalseLabel = Is(branch.FalseLabel, to) ? edgeLabel : branch.FalseLabel
                }).ToArray()
            });
            blocks.Add(new IrBasicBlock(edgeLabel, [call, new IrJump(to)]));
        }

        return function with { Blocks = blocks };
    }
}
