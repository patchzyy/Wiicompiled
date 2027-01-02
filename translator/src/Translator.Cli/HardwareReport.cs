using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.IO;
using Translator.Core.Loading;

internal static class HardwareReport
{
    // what a game can still run that needs the console's hardware. each one needs a native above it. a register
    // whose address only exists at run time can't be seen here, the runtime stops and names those.
    public static int Write(
        GameInputs game, FunctionMap? map, FunctionStartProbe probe,
        IReadOnlyDictionary<uint, IrFunction> functions, IReadOnlyDictionary<uint, GuestAbiContract> contracts,
        uint entryPoint, string path, int maxThreads)
    {
        var index = game.NativeIndex.Value;
        var natives = index.Registrations
            .Where(static entry => !entry.IsTranslatedOverride && entry.ModOverlay != NativeModOverlay.Wrapper)
            .Select(static entry => entry.Address).ToHashSet();
        // natives can call or install any guest function they name
        var named = index.GuestNames.SelectMany(name => map?.AddressesOf(name) ?? []);
        var pointers = probe.CollectDataSectionFunctionPointerTargets().Concat(game.Rels.Value.SelectMany(static rel => rel.EntryPoints))
            .Concat(named).Order();
        var findings = HardwareReach.Find(functions, contracts, entryPoint, pointers, natives.Contains, StartsFunction, maxThreads);

        // a word can look like a code address by chance. linkers pad between functions with zeros or nops
        bool StartsFunction(uint address)
        {
            var before = address - sizeof(uint);
            while (probe.ReadCode(before) is 0 or 0x60000000) before -= sizeof(uint);
            return probe.ReadCode(before) is not { } last || PpcControlFlow.EndsFunction(last);
        }

        string Name(uint address) => map?.NameOf(address) ?? $"0x{address:X8}";
        static string Describe(HardwareAccess access) =>
            $"{(access.IsWrite ? "write" : "read")}{access.SizeBytes * 8} {(access.Address is { } at ? $"0x{at:X8}" : "indexed")}";
        JsonOutput.WriteIfChanged(path, findings.Select(finding => new
        {
            Address = $"0x{finding.Function:X8}",
            Name = Name(finding.Function),
            Accesses = finding.Accesses.Select(Describe),
            Path = finding.Path.Select(Name)
        }).ToArray(), JsonOutput.Indented);
        Console.WriteLine($"[translator] Hardware access left without a native: {findings.Count:N0} function(s).");
        foreach (var finding in findings)
            Console.WriteLine($"[translator]   {string.Join(" > ", finding.Path.TakeLast(4).Select(Name))}: " +
                              string.Join(", ", finding.Accesses.Take(4).Select(Describe)));
        return findings.Count;
    }
}
