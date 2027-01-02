using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading.Tasks;
using Translator.Core.Ir;

namespace Translator.Core.Analysis;

public sealed record GuestAbiInterproceduralResult(
    IReadOnlyDictionary<uint, GuestAbiContract> Contracts,
    IReadOnlyList<IReadOnlyList<uint>> StronglyConnectedComponents);

/// <summary>
/// Computes architectural effects in guest execution order, so a callee read is suppressed once
/// the caller already defined that register, unlike a transitive union of descendant masks.
/// </summary>
public static class GuestAbiInterproceduralAnalyzer
{
    /// <remarks>
    /// If supplied, <paramref name="localContracts"/> must come from the same bodies analyzed
    /// without callee contracts and cover exactly the supplied function addresses. The same goes for
    /// <paramref name="directCallees"/> and <see cref="DirectCallees"/>.
    /// </remarks>
    public static GuestAbiInterproceduralResult Analyze(
        IReadOnlyDictionary<uint, IrFunction> functions,
        IReadOnlyDictionary<uint, GuestAbiContract>? externalContracts = null,
        bool retainBodies = true,
        int? maxDegreeOfParallelism = null,
        IReadOnlyDictionary<uint, GuestAbiContract>? localContracts = null,
        IReadOnlyDictionary<uint, uint[]>? directCallees = null)
    {
        externalContracts ??= new Dictionary<uint, GuestAbiContract>();
        var addresses = functions.Keys.OrderBy(static address => address).ToArray();

        // GuestAbiContractAnalyzer.Analyze is pure and the round's contract snapshot is frozen, so
        // per-function analyses within a round can run on any thread. Determinism comes from
        // applying results serially in ascending-ordinal order, matching the old single-threaded loop.
        var parallelOptions = new ParallelOptions
        {
            MaxDegreeOfParallelism = maxDegreeOfParallelism ?? Environment.ProcessorCount
        };

        // Mirror of `contracts` keyed by ordinal.  The fixpoint compares against
        // it from the parallel phase, where the dictionary must stay untouched.
        var current = new GuestAbiContract[addresses.Length];
        if (localContracts is not null)
        {
            if (localContracts.Count != addresses.Length)
                throw new ArgumentException("Local contracts must match the function addresses.", nameof(localContracts));
            for (var index = 0; index < addresses.Length; ++index)
            {
                if (!localContracts.TryGetValue(addresses[index], out var contract))
                    throw new ArgumentException($"Missing local contract for 0x{addresses[index]:X8}.", nameof(localContracts));
                current[index] = contract;
            }
        }

        var calleesByIndex = new uint[addresses.Length][];
        if (directCallees is not null)
        {
            if (directCallees.Count != addresses.Length)
                throw new ArgumentException("Direct callees must match the function addresses.", nameof(directCallees));
            for (var index = 0; index < addresses.Length; ++index)
            {
                if (!directCallees.TryGetValue(addresses[index], out var callees))
                    throw new ArgumentException($"Missing direct callees for 0x{addresses[index]:X8}.", nameof(directCallees));
                calleesByIndex[index] = callees;
            }
        }

        // Lazy callers must supply stable bodies and support concurrent reads.
        var bodies = retainBodies ? new IrFunction[addresses.Length] : null;
        if (bodies is not null)
        {
            for (var index = 0; index < addresses.Length; ++index) bodies[index] = functions[addresses[index]];
        }
        IrFunction Body(int index) => bodies is not null ? bodies[index] : functions[addresses[index]];

        if (localContracts is null)
        {
            Parallel.For(
                0,
                addresses.Length,
                parallelOptions,
                index => current[index] = GuestAbiContractAnalyzer.Analyze(Body(index)));
        }

        var contracts = new Dictionary<uint, GuestAbiContract>(addresses.Length);
        for (var index = 0; index < addresses.Length; ++index) contracts.Add(addresses[index], current[index]);

        var ordinals = new Dictionary<uint, int>(addresses.Length);
        for (var index = 0; index < addresses.Length; ++index) ordinals.Add(addresses[index], index);

        // Callers of each function. A function whose callees all kept their contracts reproduces
        // the same contract and can be skipped for the round; that's the only liberty taken, since
        // rounds still see a snapshot fixed at round start, preserving the original fixed point.
        // The edge scan itself is a read-only IR walk, collected in parallel per ordinal then
        // stitched serially in ascending caller order to match the single-threaded result.
        if (directCallees is null)
            Parallel.For(0, addresses.Length, parallelOptions, index => calleesByIndex[index] = DirectCallees(Body(index)));

        var callers = new List<int>?[addresses.Length];
        for (var index = 0; index < addresses.Length; ++index)
        {
            foreach (var callee in calleesByIndex[index])
            {
                if (ordinals.TryGetValue(callee, out var ordinal)) (callers[ordinal] ??= new List<int>()).Add(index);
            }
        }

        // Keep the decoded body's own summary, but callers see the dispatch winner in every round.
        var visible = new Dictionary<uint, GuestAbiContract>(contracts);
        foreach (var (address, contract) in externalContracts) visible[address] = contract;

        // recursive calls can circulate speculative arguments forever. settle definite
        // writes first, then grow recursive read sets from empty with stable kill masks.
        var components = BuildComponents(functions, contracts);
        var recursive = new bool[addresses.Length];
        foreach (var component in components)
        {
            if (component.Count == 1 && !contracts[component[0]].DirectCallTargets.Contains(component[0])) continue;
            foreach (var address in component) recursive[ordinals[address]] = true;
        }
        var solveReads = false;
        var pending = new bool[addresses.Length];
        var nextRound = new bool[addresses.Length];
        Array.Fill(pending, true);
        // Ascending ordinals of the functions this round re-analyzes, plus the
        // slot each one writes its result into.  Both are reused every round.
        var worklist = new int[addresses.Length];
        var roundResults = new GuestAbiContract?[addresses.Length];
        while (true)
        {
            var worklistCount = 0;
            for (var index = 0; index < addresses.Length; ++index)
            {
                if (pending[index]) worklist[worklistCount++] = index;
            }

            Parallel.For(0, worklistCount, parallelOptions, position =>
            {
                var ordinal = worklist[position];
                var next = GuestAbiContractAnalyzer.Analyze(Body(ordinal), visible, solveReads || !recursive[ordinal]);
                roundResults[position] = Equivalent(current[ordinal], next) ? null : next;
            });

            Array.Clear(nextRound);
            var updated = false;
            for (var position = 0; position < worklistCount; ++position)
            {
                var contract = roundResults[position];
                if (contract is null) continue;
                updated = true;
                var ordinal = worklist[position];
                var address = addresses[ordinal];
                current[ordinal] = contract;
                contracts[address] = contract;
                if (externalContracts.ContainsKey(address)) continue;
                visible[address] = contract;
                var callerList = callers[ordinal];
                if (callerList is null) continue;
                foreach (var caller in callerList) nextRound[caller] = true;
            }

            if (!updated)
            {
                if (solveReads) break;
                solveReads = true;
                recursive.CopyTo(pending, 0);
                continue;
            }

            (pending, nextRound) = (nextRound, pending);
        }

        return new GuestAbiInterproceduralResult(contracts, components);
    }

    /// <summary>
    /// The given targets plus every function that reaches one through direct calls. A contract
    /// summarizes the base bodies of its callees, so once a mod may replace one of them, a call into
    /// any function above it can't be narrowed to its contract either.
    /// </summary>
    public static IReadOnlySet<uint> WithTransitiveCallers(
        IReadOnlyDictionary<uint, GuestAbiContract> contracts,
        IReadOnlySet<uint> targets)
    {
        var result = new HashSet<uint>(targets);
        if (result.Count == 0) return result;

        var callers = new Dictionary<uint, List<uint>>();
        foreach (var (address, contract) in contracts)
        {
            foreach (var target in contract.DirectCallTargets)
            {
                if (!callers.TryGetValue(target, out var list)) callers[target] = list = new List<uint>();
                list.Add(address);
            }
        }

        var pending = new Stack<uint>(result);
        while (pending.Count != 0)
        {
            if (!callers.TryGetValue(pending.Pop(), out var list)) continue;
            foreach (var caller in list)
            {
                if (result.Add(caller)) pending.Push(caller);
            }
        }

        return result;
    }

    /// <summary>
    /// Every address this function calls directly, once, from raw IR rather than
    /// <see cref="GuestAbiContract.DirectCallTargets"/>, which omits inline save/restore thunks
    /// that the analyzer still consults when they happen to have a contract.
    /// </summary>
    public static uint[] DirectCallees(IrFunction function)
    {
        var result = new HashSet<uint>();
        foreach (var block in function.Blocks)
        {
            foreach (var instruction in block.Instructions)
            {
                if (instruction is IrCall call && GuestTargetParser.TryParseAddress(call.Target, out var target))
                    result.Add(target);
            }
        }
        return result.ToArray();
    }

    private static bool Equivalent(GuestAbiContract left, GuestAbiContract right) =>
        left.GprReadBeforeWriteMask == right.GprReadBeforeWriteMask &&
        left.GprPossibleWriteMask == right.GprPossibleWriteMask &&
        left.GprReturnMask == right.GprReturnMask &&
        left.FprReadBeforeWriteMask == right.FprReadBeforeWriteMask &&
        left.FprPossibleWriteMask == right.FprPossibleWriteMask &&
        left.FprReturnMask == right.FprReturnMask &&
        left.CrReadBeforeWriteMask == right.CrReadBeforeWriteMask &&
        left.CrPossibleWriteMask == right.CrPossibleWriteMask &&
        left.ReadsXerBeforeWrite == right.ReadsXerBeforeWrite &&
        left.MayWriteXer == right.MayWriteXer &&
        left.ReadsCtrBeforeWrite == right.ReadsCtrBeforeWrite &&
        left.MayWriteCtr == right.MayWriteCtr &&
        left.ReadsLrBeforeWrite == right.ReadsLrBeforeWrite &&
        left.MayWriteLr == right.MayWriteLr &&
        left.ReadsFpscrBeforeWrite == right.ReadsFpscrBeforeWrite &&
        left.MayWriteFpscr == right.MayWriteFpscr &&
        left.GqrReadBeforeWriteMask == right.GqrReadBeforeWriteMask &&
        left.GqrPossibleWriteMask == right.GqrPossibleWriteMask &&
        left.HidReadBeforeWriteMask == right.HidReadBeforeWriteMask &&
        left.HidPossibleWriteMask == right.HidPossibleWriteMask &&
        left.GprDefiniteWriteMask == right.GprDefiniteWriteMask &&
        left.FprDefiniteWriteMask == right.FprDefiniteWriteMask &&
        left.CrDefiniteWriteMask == right.CrDefiniteWriteMask &&
        left.DefinitelyWritesXer == right.DefinitelyWritesXer &&
        left.DefinitelyWritesCtr == right.DefinitelyWritesCtr &&
        left.DefinitelyWritesLr == right.DefinitelyWritesLr &&
        left.DefinitelyWritesFpscr == right.DefinitelyWritesFpscr &&
        left.GqrDefiniteWriteMask == right.GqrDefiniteWriteMask &&
        left.HidDefiniteWriteMask == right.HidDefiniteWriteMask &&
        left.BoundaryFlags == right.BoundaryFlags &&
        SameTargets(left.DirectCallTargets, right.DirectCallTargets);

    private static bool SameTargets(IReadOnlyList<uint> left, IReadOnlyList<uint> right)
    {
        if (ReferenceEquals(left, right)) return true;
        if (left.Count != right.Count) return false;
        for (var index = 0; index < left.Count; ++index)
        {
            if (left[index] != right[index]) return false;
        }

        return true;
    }

    private static IReadOnlyList<IReadOnlyList<uint>> BuildComponents(
        IReadOnlyDictionary<uint, IrFunction> functions,
        IReadOnlyDictionary<uint, GuestAbiContract> contracts)
    {
        // Iterative Kosaraju, not recursive Tarjan: production titles have call chains deep enough
        // to exhaust the native .NET stack before a recursive Tarjan discovers a component.
        var addresses = functions.Keys.OrderBy(static address => address).ToArray();
        var adjacency = new Dictionary<uint, uint[]>(addresses.Length);
        var reverse = addresses.ToDictionary(static address => address, static _ => new List<uint>());
        foreach (var address in addresses)
        {
            var targets = contracts[address].DirectCallTargets
                .Where(functions.ContainsKey)
                .Distinct()
                .OrderBy(static target => target)
                .ToArray();
            adjacency[address] = targets;
            foreach (var target in targets) reverse[target].Add(address);
        }

        var result = new List<IReadOnlyList<uint>>();
        foreach (var component in GraphComponents.Find<uint>(addresses, a => adjacency[a], a => reverse[a]))
        {
            component.Sort();
            result.Add(component);
        }
        result.Sort(static (left, right) => left[0].CompareTo(right[0]));
        return result;
    }
}
