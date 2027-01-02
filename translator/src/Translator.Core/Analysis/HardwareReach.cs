using Translator.Core.CodeGen;
using Translator.Core.Ir;

namespace Translator.Core.Analysis;

/// <summary>One register access. Address is null when only its base is known.</summary>
public readonly record struct HardwareAccess(uint? Address, int SizeBytes, bool IsWrite);

/// <summary>Code that runs and still talks to the console's hardware. Path leads there from a root.</summary>
public sealed record HardwareFinding(uint Function, IReadOnlyList<HardwareAccess> Accesses, IReadOnlyList<uint> Path);

/// <summary>
/// Finds the hardware access left in a game. The registers sit at the same addresses in every game, so
/// this needs no names. Natives replace what is below them, which is why the walk stops there.
/// </summary>
public static class HardwareReach
{
    private sealed record Body(HardwareAccess[] Accesses, uint[] References, uint[] NativeCases);

    public static IReadOnlyList<HardwareFinding> Find(
        IReadOnlyDictionary<uint, IrFunction> functions,
        IReadOnlyDictionary<uint, GuestAbiContract> contracts,
        uint entryPoint,
        IEnumerable<uint> pointers,
        Func<uint, bool> isNative,
        Func<uint, bool> isEntry,
        int? maxDegreeOfParallelism = null)
    {
        var addresses = functions.Keys.Order().ToArray();
        // reading a function can decode it, so everything needed from it is taken in one pass
        var bodies = addresses.AsParallel()
            .WithDegreeOfParallelism(Math.Clamp(maxDegreeOfParallelism ?? Environment.ProcessorCount, 1, 512))
            .Select(address => (address, Body: Read(address)))
            .ToDictionary(static pair => pair.address, static pair => pair.Body);
        var parents = new Dictionary<uint, uint?>();
        var queue = new Queue<uint>();
        void Visit(uint address, uint? parent)
        {
            if (bodies.ContainsKey(address) && !isNative(address) && parents.TryAdd(address, parent)) queue.Enqueue(address);
        }

        // the cases of a switch are only reached through the function they belong to
        var cases = bodies.Values.SelectMany(static body => body.NativeCases).ToHashSet();
        Visit(entryPoint, null);
        foreach (var pointer in pointers)
            if (!cases.Contains(pointer) && isEntry(pointer)) Visit(pointer, null);
        while (queue.TryDequeue(out var address))
            foreach (var target in bodies[address].References)
                Visit(target, address);

        return parents.Keys.Where(address => bodies[address].Accesses.Length != 0).Order()
            .Select(address => new HardwareFinding(address, bodies[address].Accesses, PathTo(address))).ToArray();

        Body Read(uint address)
        {
            var function = functions[address];
            var facts = CxxLinearCodeGenerator.BuildAddressFacts(function);
            // a function address taken here can be called later
            var references = contracts[address].DirectCallTargets
                .Concat(facts.Constants.Values.Where(value => functions.ContainsKey(value) && isEntry(value))).Distinct().Order().ToArray();
            uint[] nativeCases = !isNative(address) ? [] : function.Blocks.SelectMany(static block => block.Instructions)
                .OfType<IrJumpTable>().SelectMany(static table => table.Cases).Select(static entry => entry.TargetAddress).ToArray();
            return new Body(Accesses(function, facts).Distinct().ToArray(), references, nativeCases);
        }

        uint[] PathTo(uint address)
        {
            var path = new List<uint>();
            for (uint? at = address; at is { } step; at = parents[step]) path.Add(step);
            path.Reverse();
            return path.ToArray();
        }
    }

    /// <summary>The console's register windows, without the graphics pipe. Wider ranges also match the
    /// constants compilers divide with.</summary>
    public static bool IsRegister(uint address) =>
        address is >= 0xCC000000u and < 0xCC008000u or >= 0xCD000000u and < 0xCD010000u or >= 0xCD800000u and < 0xCD810000u;

    private static IEnumerable<HardwareAccess> Accesses(IrFunction function, CxxLinearCodeGenerator.AddressFacts facts)
    {
        // a call hides the base, but when the pipe is the only device in the function it can't be anything else
        var onlyPipe = !facts.Constants.Values.Any(IsRegister);
        foreach (var instruction in function.Blocks.SelectMany(static block => block.Instructions))
        {
            var (address, size, isWrite) = instruction switch
            {
                IrLoad load => (load.Address, load.SizeBytes, false),
                IrStore store => (store.Address, store.SizeBytes, true),
                _ => default
            };
            if (address is null || !facts.IsHardwareAccess(address)) continue;
            if (CxxLinearCodeGenerator.InlinedDeviceCall(address, size, isWrite, facts) is not null) continue;
            uint? known = facts.TryResolve(address, out var value) ? value : null;
            // the write gather pipe is the graphics command stream, which has natives of its own
            if (known is { } pipe ? isWrite && CxxLinearCodeGenerator.IsGpuFifoAddress(pipe) : onlyPipe) continue;
            yield return new HardwareAccess(known, size, isWrite);
        }
    }
}
