using System;
using System.Collections.Generic;
using System.Linq;

/// <summary>
/// Which functions execute each of a few addresses. Coverage is a function's sorted [start, end) pairs, and
/// the ranges of different functions can overlap. Only the addresses asked about are looked up, so every
/// function is walked once instead of once per question.
/// </summary>
internal sealed class CoverageOwners
{
    private readonly uint[] _addresses;
    // ascending, since the functions are walked in order
    private readonly List<int>?[] _owners;

    internal CoverageOwners(IEnumerable<uint[]> coverages, IEnumerable<uint> addresses)
    {
        _addresses = addresses.Distinct().Order().ToArray();
        _owners = new List<int>?[_addresses.Length];
        if (_addresses.Length == 0) return;

        var owner = 0;
        foreach (var coverage in coverages)
        {
            for (var range = 0; range < coverage.Length; range += 2)
            {
                var index = Array.BinarySearch(_addresses, coverage[range]);
                for (index = index >= 0 ? index : ~index; index < _addresses.Length && _addresses[index] < coverage[range + 1]; index++)
                    (_owners[index] ??= []).Add(owner);
            }
            owner++;
        }
    }

    /// <summary>True when one function executes both addresses.</summary>
    internal bool Share(uint first, uint second)
    {
        if (OwnersOf(first) is not { } left || OwnersOf(second) is not { } right) return false;
        for (int i = 0, j = 0; i < left.Count && j < right.Count;)
        {
            if (left[i] == right[j]) return true;
            if (left[i] < right[j]) i++;
            else j++;
        }
        return false;
    }

    private List<int>? OwnersOf(uint address)
    {
        var index = Array.BinarySearch(_addresses, address);
        return index >= 0 ? _owners[index] : throw new ArgumentException($"0x{address:X8} was not looked up.", nameof(address));
    }
}
