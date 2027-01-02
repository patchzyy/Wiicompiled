using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core;

/// <summary>
/// Function starts that only the map or a pointer claims. One that doesn't translate is skipped with its
/// reason, since nothing proves it is code.
/// </summary>
internal sealed class SpeculativeStarts
{
    private readonly List<(uint Address, string Reason)> _skipped = [];

    /// <summary>In address order. Only read it when no attempt is running.</summary>
    internal IReadOnlyList<(uint Address, string Reason)> Skipped => _skipped.OrderBy(static skip => skip.Address).ToArray();

    /// <summary>Null when the start was skipped. Safe to call from many threads at once.</summary>
    internal T? Attempt<T>(uint address, Func<T> translate) where T : class
    {
        try
        {
            return translate();
        }
        catch (Exception ex) when (!MemoryFailure.IsCauseOf(ex))
        {
            lock (_skipped) _skipped.Add((address, ex.Message));
            return null;
        }
    }
}
