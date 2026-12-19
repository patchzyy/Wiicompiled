using System;
using System.Collections.Generic;

namespace Translator.Core.Analysis;

internal static class GraphComponents
{
    // Iterative Kosaraju keeps deep call graphs and control flow off the host stack.
    public static IEnumerable<List<T>> Find<T>(
        IEnumerable<T> roots, Func<T, IReadOnlyList<T>> successors,
        Func<T, IReadOnlyList<T>> predecessors, IEqualityComparer<T>? comparer = null) where T : notnull
    {
        var visited = new HashSet<T>(comparer);
        var finishOrder = new List<T>();
        var traversal = new Stack<(T Address, int NextTarget)>();
        foreach (var root in roots)
        {
            if (!visited.Add(root)) continue;

            traversal.Push((root, 0));
            while (traversal.Count != 0)
            {
                var (address, nextTarget) = traversal.Pop();
                var targets = successors(address);
                if (nextTarget < targets.Count)
                {
                    traversal.Push((address, nextTarget + 1));
                    var target = targets[nextTarget];
                    if (visited.Add(target)) traversal.Push((target, 0));
                    continue;
                }

                finishOrder.Add(address);
            }
        }

        visited.Clear();
        var pending = new Stack<T>();
        for (var orderIndex = finishOrder.Count - 1; orderIndex >= 0; --orderIndex)
        {
            var root = finishOrder[orderIndex];
            if (!visited.Add(root)) continue;
            var component = new List<T>();
            pending.Push(root);
            while (pending.Count != 0)
            {
                var address = pending.Pop();
                component.Add(address);
                foreach (var caller in predecessors(address))
                    if (visited.Add(caller)) pending.Push(caller);
            }

            yield return component;
        }
    }
}
