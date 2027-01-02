using Translator.Core.CodeGen;
using static Translator.Tests.FastgenPressureCorpus;

namespace Translator.Tests;

internal static class FastgenCaseCorpus
{
    internal static IEnumerable<Plan> Band(uint start, IEnumerable<Plan> cases, int rowBudget = 1500)
    {
        Assert.InRange(rowBudget, 1, 1800);
        var addresses = new HashSet<uint>();
        var names = new HashSet<(string, int, bool)>();
        int rows = 0;
        foreach (var plan in cases)
        {
            Assert.InRange(plan.Address, start, start + 0xFFE00);
            Assert.Equal(0u, plan.Address & 0x1FF);
            Assert.True(addresses.Add(plan.Address), $"duplicate entry {plan.Address:X8}");
            Assert.True(names.Add((plan.Exercise.Name, plan.Live, plan.Jump)), $"duplicate case {plan.Exercise.Name}");
            if (plan.Exercise.Blocks is { } blocks)
            {
                Assert.NotEmpty(blocks);
                Assert.All(blocks, block => Assert.NotEmpty(block.Instructions));
            }
            else if (plan.Exercise.Condition is null) Assert.NotEmpty(plan.Exercise.Ops);
            rows += plan.StateFree ? 3 : 1;
            yield return plan;
        }
        Assert.InRange(rows, 1, rowBudget);
    }

    internal static void AssertDistinct(IEnumerable<Plan> cases)
    {
        var entries = new HashSet<uint>();
        foreach (var plan in cases)
        {
            Assert.True(entries.Add(plan.Address));
            if (plan.StateFree) Assert.True(entries.Add(plan.Caller));
        }
    }

    internal static HashSet<(string Kind, string Symbol)> Entries(IEnumerable<string> lines, string profile)
    {
        var rows = lines.Select(line => line.Split('\t'))
            .Where(row => (row[0] == profile || row[0] == "shared") && (row[1] is "function" or "variant"))
            .Select(row => (Kind: row[1], Symbol: row[3])).ToArray();
        Assert.InRange(rows.Length, 1, 9999);
        var symbols = rows.ToHashSet();
        Assert.Equal(rows.Length, symbols.Count);
        return symbols;
    }

    internal static void Export(string root, Plan[] cases, bool nestedCalls = false)
    {
        AssertDistinct(cases);
        var region = nestedCalls ? new Dictionary<uint, GuestStateFreeEmissionFacts>() : null;
        FastgenCoverageTests.Export(root, (translator, options) =>
            cases.SelectMany(plan => Translate(translator, options, plan, region)));

        var rows = File.ReadLines(Path.Combine(root, "build_shards", "fastgen.tsv")).Skip(1).ToArray();
        foreach (var profile in new[] { "base", "mod" })
        {
            var symbols = Entries(rows, profile);
            // the ordinary export includes the short, single-page and crossing fills.
            for (uint address = 0x80090CC0; address <= 0x80091100; address += 64)
                Assert.Contains(("function", $"func_{address:X8}"), symbols);
            foreach (var plan in cases)
            {
                Assert.Contains(("function", $"func_{plan.Address:X8}"), symbols);
                if (!plan.StateFree) continue;
                Assert.Contains(("variant", $"func_{plan.Address:X8}_statefree"), symbols);
                Assert.Contains(("function", $"func_{plan.Caller:X8}"), symbols);
            }
        }
    }
}
