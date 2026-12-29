using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;

namespace Translator.Core.Translation;

public sealed record GqrConstantFlow(
    IReadOnlyDictionary<string, IReadOnlyDictionary<string, uint>> In);

/// <summary>How the writes to one invariant GQR in a function relate to its invariant value.</summary>
public enum GqrInvariantWriteKind : byte
{
    /// <summary>The function never writes the register.</summary>
    None,
    /// <summary>Every write provably stores the invariant value.</summary>
    ProvenInvariant,
    /// <summary>Some write stores a value the analysis cannot pin down; it gets a runtime check.</summary>
    Unproven,
    /// <summary>Some write provably stores a different constant, so the invariant cannot hold.</summary>
    Violated
}

/// <summary>
/// Forward must-constant propagation used only to specialize PSQ helpers.
/// <para>
/// <c>invariants</c> are whole-program facts (GQR key to value) that hold at every program point:
/// at entry, after any call and after any write. The caller establishes them: every translated
/// write to such a register either provably stores the value or gets a runtime check from
/// <see cref="EnforceInvariants"/> before the next instruction can use it.
/// </para>
/// </summary>
public static class GqrConstantPropagation
{
    private static readonly StringComparer Comparer = StringComparer.OrdinalIgnoreCase;

    /// <summary>Runtime helper that stops the program when an invariant GQR write would break it.</summary>
    public const string InvariantCheckTarget = "PPC_CheckGqrInvariant";

    public static GqrConstantFlow Analyze(
        IrFunction function,
        IReadOnlyDictionary<string, uint>? entryConstants = null,
        IReadOnlyDictionary<uint, byte>? calleeWriteMasks = null,
        IReadOnlyDictionary<string, uint>? invariants = null)
    {
        entryConstants = WithInvariants(entryConstants, invariants);
        var cfg = IrCfg.Build(function);
        var input = function.Blocks.ToDictionary(b => b.Label, _ => new Dictionary<string, uint>(Comparer), Comparer);
        var output = function.Blocks.ToDictionary(b => b.Label, _ => new Dictionary<string, uint>(Comparer), Comparer);
        var outputInitialized = function.Blocks.ToDictionary(b => b.Label, _ => false, Comparer);
        var changed = true;
        var iterations = 0;
        while (changed)
        {
            var iterationLimit = Math.Max(256, function.Blocks.Count * 4 + 16);
            if (++iterations > iterationLimit)
                return UnknownFlow(function);
            changed = false;
            foreach (var block in function.Blocks)
            {
                var isEntry = Comparer.Equals(block.Label, function.EntryLabel);
                var predecessors = cfg.Predecessors(block.Label)
                    .Where(p => outputInitialized[p]).ToArray();
                // An uninitialized predecessor is lattice top, not an empty
                // constant map. Do not manufacture a bottom state for blocks
                // that have not become reachable from the entry yet.
                if (!isEntry && predecessors.Length == 0)
                    continue;
                var state = isEntry
                    ? Intersect(predecessors.Select(p => output[p]).Prepend(
                        new Dictionary<string, uint>(entryConstants ?? new Dictionary<string, uint>(), Comparer)))
                    : Intersect(predecessors.Select(p => output[p]));
                var newInput = new Dictionary<string, uint>(state, Comparer);
                foreach (var instruction in block.Instructions)
                    Transfer(instruction, state, output, calleeWriteMasks, invariants);
                if (!Same(input[block.Label], newInput)) { input[block.Label] = newInput; changed = true; }
                if (!Same(output[block.Label], state)) { output[block.Label] = state; changed = true; }
                if (!outputInitialized[block.Label]) { outputInitialized[block.Label] = true; changed = true; }
            }
        }
        return new GqrConstantFlow(
            input.ToDictionary(p => p.Key, p => (IReadOnlyDictionary<string, uint>)p.Value, Comparer));
    }

    /// <param name="invariantsOnly">
    /// Specialize from <paramref name="invariants"/> alone, ignoring every flow fact. For a body that
    /// can be entered at labels the CFG does not show, where only whole-program facts are safe.
    /// </param>
    public static IrFunction Specialize(
        IrFunction function,
        IReadOnlyDictionary<string, uint>? entryConstants = null,
        IReadOnlyDictionary<uint, byte>? calleeWriteMasks = null,
        bool requireRuntimeGuard = false,
        bool resolvedOnly = false,
        IReadOnlyDictionary<string, uint>? invariants = null,
        bool invariantsOnly = false)
    {
        if (invariantsOnly && invariants is not { Count: > 0 }) return function;
        var flow = invariantsOnly ? null : Analyze(function, entryConstants, calleeWriteMasks, invariants);
        var blocks = new List<IrBasicBlock>(function.Blocks.Count);
        foreach (var block in function.Blocks)
        {
            var state = new Dictionary<string, uint>(
                flow is null ? invariants! : flow.In[block.Label], Comparer);
            var instructions = new List<IrInstruction>(block.Instructions.Count);
            foreach (var instruction in block.Instructions)
            {
                var rewritten = TrySpecializePsq(instruction, state, requireRuntimeGuard, resolvedOnly, invariants);
                instructions.Add(rewritten);
                if (flow is not null) Transfer(instruction, state, null, calleeWriteMasks, invariants);
            }
            blocks.Add(new IrBasicBlock(block.Label, instructions));
        }
        return new IrFunction(function.Name, function.EntryLabel, blocks);
    }

    /// <summary>
    /// checks unproven writes before they execute, or immediately afterwards for a dynamic spr index.
    /// </summary>
    /// <param name="invariantsOnly">
    /// Prove a write from its own operand and the invariants alone, ignoring every flow fact. For a
    /// body that can be resumed at a label the CFG does not show, where an earlier constant load into
    /// the source register may never have run.
    /// </param>
    public static IrFunction EnforceInvariants(
        IrFunction function,
        IReadOnlyDictionary<string, uint>? invariants,
        bool invariantsOnly = false)
    {
        if (invariants is not { Count: > 0 }) return function;
        var unproven = FindInvariantWrites(function, invariants, invariantsOnly)
            .Where(site => site.Kind == GqrInvariantWriteKind.Unproven || site.Kind == GqrInvariantWriteKind.Violated)
            .Select(site => site.Instruction)
            .ToHashSet(ReferenceEqualityComparer.Instance);
        if (unproven.Count == 0) return function;

        IrCall Check(string key, IrValue value) => new(string.Empty, InvariantCheckTarget,
            [IrValue.Imm(key[3] - '0'), IrValue.Imm(invariants[key]), value]);

        var blocks = new List<IrBasicBlock>(function.Blocks.Count);
        foreach (var block in function.Blocks)
        {
            var instructions = new List<IrInstruction>(block.Instructions.Count + 1);
            foreach (var instruction in block.Instructions)
            {
                if (!unproven.Contains(instruction))
                {
                    instructions.Add(instruction);
                    continue;
                }
                var write = GqrWrite(instruction);
                if (write is { } known) instructions.Add(Check(known.Key, known.Value));
                instructions.Add(instruction);
                if (write is null)
                    foreach (var key in invariants.Keys) instructions.Add(Check(key, IrValue.Register(key)));
            }
            blocks.Add(new IrBasicBlock(block.Label, instructions));
        }
        return new IrFunction(function.Name, function.EntryLabel, blocks);
    }

    /// <summary>The strongest violation among a function's writes to <paramref name="key"/>.</summary>
    public static GqrInvariantWriteKind ClassifyInvariantWrites(IrFunction function, string key, uint value)
    {
        var kind = GqrInvariantWriteKind.None;
        var invariants = new Dictionary<string, uint>(Comparer) { [key] = value };
        foreach (var site in FindInvariantWrites(function, invariants))
            if (site.Kind > kind) kind = site.Kind;
        return kind;
    }

    private static IEnumerable<(IrInstruction Instruction, GqrInvariantWriteKind Kind)> FindInvariantWrites(
        IrFunction function,
        IReadOnlyDictionary<string, uint> invariants,
        bool invariantsOnly = false)
    {
        // Callee effects do not matter: the invariant registers are re-established after every call.
        var flow = invariantsOnly ? null : Analyze(function, invariants: invariants);
        var result = new List<(IrInstruction, GqrInvariantWriteKind)>();
        foreach (var block in function.Blocks)
        {
            var state = new Dictionary<string, uint>(flow is null ? invariants : flow.In[block.Label], Comparer);
            foreach (var instruction in block.Instructions)
            {
                if (GqrWrite(instruction) is { } write && invariants.TryGetValue(write.Key, out var expected))
                {
                    var kind = !TryValue(write.Value, state, out var stored, invariants)
                        ? GqrInvariantWriteKind.Unproven
                        : stored == expected
                            ? GqrInvariantWriteKind.ProvenInvariant
                            : GqrInvariantWriteKind.Violated;
                    result.Add((instruction, kind));
                }
                else if (instruction is IrCall { Arguments: [{ Constant: null }, _] } call &&
                         call.Target.Equals("PPC_WriteSpr", StringComparison.OrdinalIgnoreCase))
                {
                    result.Add((instruction, GqrInvariantWriteKind.Unproven));
                }
                if (flow is not null) Transfer(instruction, state, null, null, invariants);
            }
        }
        return result;
    }

    private static IReadOnlyDictionary<string, uint>? WithInvariants(
        IReadOnlyDictionary<string, uint>? constants,
        IReadOnlyDictionary<string, uint>? invariants)
    {
        if (invariants is not { Count: > 0 }) return constants;
        var merged = new Dictionary<string, uint>(constants ?? new Dictionary<string, uint>(), Comparer);
        foreach (var pair in invariants) merged[pair.Key] = pair.Value;
        return merged;
    }

    private static IrInstruction TrySpecializePsq(
        IrInstruction instruction,
        IReadOnlyDictionary<string, uint> state,
        bool requireRuntimeGuard,
        bool resolvedOnly,
        IReadOnlyDictionary<string, uint>? invariants)
    {
        // An invariant needs no entry guard: it holds everywhere, whatever the caller.
        bool Guard(string key) => requireRuntimeGuard && invariants?.ContainsKey(key) != true;
        if (instruction is IrResolvedPsqLoad load && load.KnownGqr is null &&
            state.TryGetValue($"gqr{load.I}", out var loadGqr))
            return load with { KnownGqr = loadGqr, GuardKnownGqr = Guard($"gqr{load.I}") };
        if (instruction is IrResolvedPsqStore store && store.KnownGqr is null &&
            state.TryGetValue($"gqr{store.I}", out var storeGqr))
            return store with { KnownGqr = storeGqr, GuardKnownGqr = Guard($"gqr{store.I}") };
        if (resolvedOnly) return instruction;
        if (instruction is not IrCall call) return instruction;
        var isLoad = call.Target.Equals("PPC_PsqL", StringComparison.OrdinalIgnoreCase);
        var isStore = call.Target.Equals("PPC_PsqSt", StringComparison.OrdinalIgnoreCase);
        var indexArgument = isLoad ? 2 : isStore ? 3 : -1;
        if (indexArgument < 0 || call.Arguments.Count <= indexArgument ||
            !TryValue(call.Arguments[indexArgument], state, out var index) || index >= 8 ||
            !state.TryGetValue($"gqr{index}", out var gqr)) return instruction;
        var suffix = Guard($"gqr{index}") ? "KnownGuarded" : "Known";
        return call with { Target = $"{call.Target}{suffix}_{gqr:X8}" };
    }

    private static void Transfer(IrInstruction instruction, Dictionary<string, uint> state,
        IReadOnlyDictionary<string, Dictionary<string, uint>>? predecessorOut,
        IReadOnlyDictionary<uint, byte>? calleeWriteMasks,
        IReadOnlyDictionary<string, uint>? invariants = null)
    {
        TransferCore(instruction, state, predecessorOut, calleeWriteMasks, invariants);
        if (invariants is null) return;
        foreach (var pair in invariants) state[pair.Key] = pair.Value;
    }

    private static void TransferCore(IrInstruction instruction, Dictionary<string, uint> state,
        IReadOnlyDictionary<string, Dictionary<string, uint>>? predecessorOut,
        IReadOnlyDictionary<uint, byte>? calleeWriteMasks,
        IReadOnlyDictionary<string, uint>? invariants)
    {
        switch (instruction)
        {
            case IrAssign assign:
                SetOrKill(assign.Destination, assign.Value, state, invariants);
                break;
            case IrBinary binary:
                if (TryValue(binary.Left, state, out var left, invariants) && TryValue(binary.Right, state, out var right, invariants) &&
                    TryBinary(binary.Op, left, right, out var result)) state[binary.Destination] = result;
                else state.Remove(binary.Destination);
                break;
            case IrPhi phi:
                if (predecessorOut != null && phi.Sources.Count != 0)
                {
                    uint? value = null;
                    var valid = true;
                    foreach (var source in phi.Sources)
                    {
                        if (!predecessorOut.TryGetValue(source.Key, out var pred) || !pred.TryGetValue(source.Value, out var incoming) ||
                            (value.HasValue && value.Value != incoming)) { valid = false; break; }
                        value = incoming;
                    }
                    if (valid && value.HasValue) state[phi.Destination] = value.Value; else state.Remove(phi.Destination);
                }
                else state.Remove(phi.Destination);
                break;
            case IrLoad load:
                state.Remove(load.Destination);
                break;
            case IrResolvedLoad or IrResolvedLoadPair or IrResolvedPsqLoad:
                foreach (var destination in IrRegisterDataFlow.Definitions(instruction))
                    state.Remove(destination);
                break;
            case IrCall call when IsGuestCall(call.Target):
                PreserveUnmodifiedGqrsAcrossCall(call.Target, state, calleeWriteMasks);
                break;
            case IrCall call:
                if (!string.IsNullOrWhiteSpace(call.Destination)) state.Remove(call.Destination);
                var effect = GuestHelperEffectCatalog.Analyze(call);
                var mask = HelperGqrWriteMask(call, effect);
                if (mask != 0 || HasImplicitWrites(call, effect))
                {
                    foreach (var name in state.Keys.Where(name => HelperWrites(call, effect, mask, name)).ToArray())
                        state.Remove(name);
                }
                break;
            case IrIndirectCall:
                state.Clear();
                break;
        }
    }

    private static (string Key, IrValue Value)? GqrWrite(IrInstruction instruction) => instruction switch
    {
        IrAssign assign when GqrKey(assign.Destination) is { } key => (key, assign.Value),
        IrCall { Arguments: [{ Constant: >= 912 and <= 919 } spr, var value] } call
            when call.Target.Equals("PPC_WriteSpr", StringComparison.OrdinalIgnoreCase) =>
            ($"gqr{spr.Constant - 912}", value),
        _ => null
    };

    internal static byte HelperGqrWriteMask(IrCall call, GuestHelperEffect effect)
    {
        if (call.Target.Equals("PPC_WriteSpr", StringComparison.OrdinalIgnoreCase))
        {
            if (call.Arguments.Count == 0 || call.Arguments[0].Constant is not { } spr)
                return byte.MaxValue;
            return spr is >= 912 and <= 919 ? (byte)(1 << (int)(spr - 912)) : (byte)0;
        }
        const GuestCallBoundaryFlags opaque = GuestCallBoundaryFlags.RequiresCompleteContext |
            GuestCallBoundaryFlags.CanSuspend | GuestCallBoundaryFlags.CanSwitchThreads |
            GuestCallBoundaryFlags.InvokesGuestCode;
        return (effect.BoundaryFlags & opaque) != 0 ? byte.MaxValue : (byte)0;
    }

    internal static bool HasImplicitWrites(IrCall call, GuestHelperEffect effect) =>
        effect.GprWriteMask != 0 || effect.WritesCtr || effect.WritesLr ||
        call.Target.Equals("PPC_WriteSpr", StringComparison.OrdinalIgnoreCase) ||
        (effect.WritesXer && !RegisterNameUtils.StripNumericSuffixSpan(call.Destination.AsSpan())
            .Equals("xer", StringComparison.OrdinalIgnoreCase));

    internal static bool HelperWrites(IrCall call, GuestHelperEffect effect, byte gqrMask, string name)
    {
        if (gqrMask != 0 && GqrKey(name) is { } key)
            return (gqrMask & (1 << (key[3] - '0'))) != 0;
        var baseName = RegisterNameUtils.StripNumericSuffixSpan(name.AsSpan());
        if (call.Target.Equals("PPC_WriteSpr", StringComparison.OrdinalIgnoreCase))
        {
            var spr = call.Arguments.Count == 0 ? null : call.Arguments[0].Constant;
            if ((spr is null or 26 && baseName.Equals("srr0", StringComparison.OrdinalIgnoreCase)) ||
                (spr is null or 27 && baseName.Equals("srr1", StringComparison.OrdinalIgnoreCase)) ||
                (spr is null or 920 && baseName.Equals("hid2", StringComparison.OrdinalIgnoreCase)) ||
                (spr is null or 1008 && baseName.Equals("hid0", StringComparison.OrdinalIgnoreCase)) ||
                (spr is null or 1009 && baseName.Equals("hid1", StringComparison.OrdinalIgnoreCase)))
                return true;
        }
        return (effect.WritesXer && baseName.Equals("xer", StringComparison.OrdinalIgnoreCase)) ||
               (effect.WritesCtr && baseName.Equals("ctr", StringComparison.OrdinalIgnoreCase)) ||
               (effect.WritesLr && baseName.Equals("lr", StringComparison.OrdinalIgnoreCase)) ||
               (effect.GprWriteMask != 0 && baseName.Length >= 2 && baseName[0] is 'r' or 'R' &&
                int.TryParse(baseName[1..], out var gpr) && gpr is >= 0 and < 32 &&
                (effect.GprWriteMask & (1u << gpr)) != 0);
    }

    private static void SetOrKill(string destination, IrValue value, Dictionary<string, uint> state,
        IReadOnlyDictionary<string, uint>? invariants)
    {
        var key = GqrKey(destination) ?? destination;
        if (TryValue(value, state, out var constant, invariants)) state[key] = constant;
        else state.Remove(key);
    }

    private static bool TryValue(IrValue value, IReadOnlyDictionary<string, uint> state, out uint constant,
        IReadOnlyDictionary<string, uint>? invariants = null)
    {
        if (value is { Kind: "const", Constant: { } immediate }) { constant = unchecked((uint)immediate); return true; }
        if (value is { Kind: "register", RegisterName: { } name } && state.TryGetValue(name, out constant)) return true;
        // Any SSA version of an invariant GQR (an mfspr read) holds the invariant value.
        if (value is { Kind: "register", RegisterName: { } register } && invariants is not null &&
            GqrKey(register) is { } gqrKey && invariants.TryGetValue(gqrKey, out constant)) return true;
        constant = 0; return false;
    }

    private static bool TryBinary(string op, uint left, uint right, out uint value)
    {
        value = op.ToLowerInvariant() switch
        {
            "add" or "add_u" => unchecked(left + right),
            "sub" or "sub_u" => unchecked(left - right),
            "or" => left | right,
            "and" => left & right,
            "xor" => left ^ right,
            "shl" => left << ((int)right & 31),
            "rotl" => (left << ((int)right & 31)) | (left >> ((32 - (int)right) & 31)),
            "shr" or "shr_u" => left >> ((int)right & 31),
            _ => 0
        };
        return op.ToLowerInvariant() is "add" or "add_u" or "sub" or "sub_u" or "or" or "and" or "xor" or "shl" or "shr" or "shr_u" or "rotl";
    }

    private static Dictionary<string, uint> Intersect(IEnumerable<Dictionary<string, uint>> maps)
    {
        var list = maps.ToArray();
        var result = new Dictionary<string, uint>(list[0], Comparer);
        foreach (var key in result.Keys.ToArray())
            if (list.Skip(1).Any(map => !map.TryGetValue(key, out var value) || value != result[key])) result.Remove(key);
        return result;
    }
    private static bool Same(IReadOnlyDictionary<string, uint> a, IReadOnlyDictionary<string, uint> b) =>
        a.Count == b.Count && a.All(p => b.TryGetValue(p.Key, out var value) && value == p.Value);
    private static bool IsGuestCall(string target) => target.StartsWith("func_", StringComparison.OrdinalIgnoreCase) ||
        target.StartsWith("0x", StringComparison.OrdinalIgnoreCase) || uint.TryParse(target, out _);

    private static void PreserveUnmodifiedGqrsAcrossCall(
        string target,
        Dictionary<string, uint> state,
        IReadOnlyDictionary<uint, byte>? calleeWriteMasks)
    {
        var writeMask = TryGuestAddress(target, out var address) &&
                        calleeWriteMasks is not null &&
                        calleeWriteMasks.TryGetValue(address, out var knownMask)
            ? knownMask
            : (byte)0xFF;
        var preserved = state
            .Where(pair => GqrKey(pair.Key) is { } key &&
                           (writeMask & (1 << (key[3] - '0'))) == 0)
            .ToArray();
        state.Clear();
        foreach (var pair in preserved)
            state[GqrKey(pair.Key)!] = pair.Value;
    }

    public static bool TryGuestAddress(string target, out uint address) =>
        GuestTargetParser.TryParseAddressOrDecimal(target, out address);

    internal static string? TryGetGqrKey(string name) => GqrKey(name);
    private static GqrConstantFlow UnknownFlow(IrFunction function)
    {
        var unknown = function.Blocks.ToDictionary(
            block => block.Label,
            _ => (IReadOnlyDictionary<string, uint>)new Dictionary<string, uint>(Comparer),
            Comparer);
        return new GqrConstantFlow(unknown);
    }
    private static string? GqrKey(string name)
    {
        var baseName = RegisterNameUtils.StripNumericSuffix(name);
        return baseName.Length == 4 && baseName.StartsWith("gqr", StringComparison.OrdinalIgnoreCase) &&
               baseName[3] is >= '0' and <= '7' ? baseName.ToLowerInvariant() : null;
    }
}
