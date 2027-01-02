using System.Buffers.Binary;
using Translator.Core.Disassembly;
using Translator.Core.Loading;
using Translator.Core.Translation;

namespace Translator.Core.Mods.Packs;

/// <param name="Disabled">Natives that step back, so the game's own function runs with the pack's patch.</param>
/// <param name="Notes">Patches of an official product that lose to a native on purpose.</param>
public sealed record NativePrecedenceResult(IReadOnlySet<uint> Disabled, IReadOnlyList<string> Notes);

/// <summary>
/// Makes sure every patch to code really runs. A native replaces the function a pack patched, so it
/// steps back, unless what is left of the original can't run without the console's hardware or the
/// state the native keeps. A pack like that is refused, which is better than ignoring its patch.
/// </summary>
public sealed class NativePrecedence
{
    private const string SystemSources = "hle/";

    // these natives keep nothing to themselves, so the game's own version can always take their place
    private static readonly HashSet<string> Interchangeable =
        ["EGG::Decomp::decodeSZS", "OSReport", "OSPanic"];

    private readonly ProgramImage _image;
    private readonly FunctionMap? _map;
    private readonly IReadOnlyList<AddressRange> _executable;
    private readonly IReadOnlyList<AddressRange> _added;
    private readonly CodeChanges _changes;
    private readonly ILookup<uint, RuntimeNativeRegistration> _natives;
    private readonly uint _entryPoint;
    // the code before and after the changes
    private readonly ProgramImage _before;
    private readonly ProgramImage _after;
    private uint[] _starts;
    private readonly HashSet<uint> _knownStarts;
    // starts that can't be a part of the function in front of them
    private readonly HashSet<uint> _separate;
    // the instructions natives replace, with the native
    private readonly Dictionary<uint, uint> _covered = [];
    // natives whose function has a switch that can't be followed
    private readonly HashSet<uint> _open = [];
    private readonly Dictionary<(uint Function, ProgramImage Image), Dictionary<uint, IReadOnlyList<uint>>> _switches = [];

    /// <param name="executable">All code of the game, its modules and what the pack added.</param>
    /// <param name="added">The part of it that is the pack's.</param>
    public NativePrecedence(RuntimeNativeIndex natives, ProgramImage image, FunctionMap? map, uint entryPoint,
        IReadOnlyList<AddressRange> executable, IReadOnlyList<AddressRange> added, CodeChanges changes)
    {
        _image = image;
        _map = map;
        _executable = executable;
        _added = added;
        _changes = changes;
        _natives = natives.Registrations.ToLookup(static native => native.Address);
        _entryPoint = entryPoint;
        _before = With(image, changes.Originals);
        _after = With(image, changes.Words);
        var addresses = map?.Addresses ?? [];
        _separate = addresses.Where(address => map!.NameOf(address) is not null).Concat(_natives.Select(static group => group.Key))
            .Concat(CalledAddresses()).Append(entryPoint).ToHashSet();
        _starts = addresses.Concat(_separate).Where(IsCode).Distinct().Order().ToArray();
        _knownStarts = _starts.ToHashSet();
    }

    private static ProgramImage With(ProgramImage image, IReadOnlyDictionary<uint, uint> words)
    {
        var memory = (byte[])image.Memory.Clone();
        foreach (var (address, word) in words)
            if (image.Contains(address, 4)) BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(image.GetOffset(address, 4)), word);
        return new ProgramImage(memory, image.UsedRange, image.DolRange, image.RelRange, image.Sha256, image.MemoryBase);
    }

    /// <param name="official">The natives were written for this pack, so what they replace is a choice.</param>
    /// <exception cref="PackException">A patch can't run.</exception>
    public NativePrecedenceResult Resolve(bool official)
    {
        var disabled = new HashSet<uint>();
        var notes = new List<string>();
        void Refuse(string reason)
        {
            if (!official) throw new PackException(reason);
            if (!notes.Contains(reason)) notes.Add(reason);
        }

        void StepBack(uint address, Func<bool> canRunOriginal)
        {
            var natives = _natives[address].ToArray();
            // a wrapper runs the patched function itself
            if (natives.All(static native => native.ModOverlay == NativeModOverlay.Wrapper)) return;
            if (official && natives.All(static native => native.ModOverlay != NativeModOverlay.Unspecified)) return;
            if (natives.All(IsInterchangeable) || canRunOriginal()) disabled.Add(address);
            else Refuse($"The mod changes a part of {Describe(address)}, which WiiCompiled replaces as a whole.");
        }

        foreach (var address in _natives.Select(static group => group.Key).Order())
        {
            var (original, isOpen) = Flow([address], _before);
            foreach (var instruction in original) _covered.TryAdd(instruction, address);
            if (isOpen) _open.Add(address);
            var (now, canReachMore) = Flow([address, .. _changes.ReturnPoints.Where(original.Contains)], _after);
            // a changed table can lead a switch somewhere else
            if (now.Any(_changes.Words.ContainsKey) || !now.SetEquals(original))
                // or nothing is left of the original
                StepBack(address, () => !canReachMore && now.All(at => !original.Contains(at) || _changes.Words.ContainsKey(at)));
        }

        AddHiddenStarts();
        var others = _changes.Words.Keys.Where(address => !_covered.ContainsKey(address) && IsCode(address)).ToLookup(OwnerOf);
        // nothing else is known to run these, so they count as a part of the native's function
        foreach (var native in others.Select(static group => group.Key).OfType<uint>().Order())
            if (!disabled.Contains(native)) StepBack(native, static () => false);
        foreach (var function in others[null].Select(FunctionOf).OfType<uint>().Distinct().Order().ToArray())
        {
            if (FindNativeAbove(function, disabled) is { } native)
                Refuse($"The mod changes {Describe(function)}, which only {Describe(native)} used and WiiCompiled replaces.");
        }
        return new NativePrecedenceResult(disabled, notes);
    }

    private static bool IsInterchangeable(RuntimeNativeRegistration native) =>
        !native.SourceFile.Replace('\\', '/').StartsWith(SystemSources, StringComparison.Ordinal) || Interchangeable.Contains(native.GuestName);

    /// <summary>
    /// The instructions a function runs from <paramref name="entries"/> on, without the ones it calls.
    /// Follows jumps into code of the pack and back.
    /// </summary>
    /// <returns>Also whether the function can have more, behind a switch whose cases aren't known.</returns>
    private (HashSet<uint> Instructions, bool IsOpen) Flow(IReadOnlyList<uint> entries, ProgramImage image)
    {
        var seen = new HashSet<uint>();
        var starts = entries.ToHashSet();
        var isOpen = false;
        var queue = new Queue<uint>(starts);
        while (queue.TryDequeue(out var address))
        {
            while (IsCode(address) && seen.Add(address))
            {
                var word = Read(address, image);
                var next = address + 4;
                if (PpcControlFlow.TryDecodeRelativeBranchTarget(address, word, out var target))
                {
                    // a jump to another function is a call in the last place
                    if (!starts.Contains(target) && IsStart(target) && !_added.Any(range => range.Contains(target))) break;
                    address = target;
                    continue;
                }
                if (PpcControlFlow.TryDecodeConditionalRelativeBranchTarget(address, word, out target) && (word & 1) == 0)
                    queue.Enqueue(target);
                if (PpcControlFlow.IsBctr(word))
                {
                    // the map can have the cases as functions, because the table points at them
                    var cases = SwitchTargets(entries[0], address, image);
                    foreach (var item in cases)
                        if (starts.Add(item)) queue.Enqueue(item);
                    if (cases.Count != 0 || !IsSwitch(address, image)) break;
                    isOpen = true;
                    // they usually follow the jump
                    if (IsStart(next)) break;
                }
                else if (EndsFlow(word)) break;
                address = next;
            }
        }
        return (seen, isOpen);
    }

    // zero is no instruction, so the function ended before
    private static bool EndsFlow(uint word) => word is 0 or 0x4C000064 || PpcControlFlow.IsReturn(word);

    /// <summary>The cases of the switch at <paramref name="address"/>, as the translation finds them. Empty for any other jump.</summary>
    private IReadOnlyList<uint> SwitchTargets(uint function, uint address, ProgramImage image)
    {
        if (!_switches.TryGetValue((function, image), out var switches))
        {
            using var disassembler = new PpcDisassembler();
            var limits = TranslationOptions.Default;
            _switches[(function, image)] = switches =
                (disassembler.TryDisassembleFunction(image, function, limits.MaxInstructions, limits.MaxBytes, _knownStarts) ?? [])
                .Where(static instruction => PpcControlFlow.IsBctr(instruction.Word))
                .ToDictionary(static instruction => instruction.Address, static instruction => instruction.BranchTargets);
        }
        return switches.GetValueOrDefault(address) ?? [];
    }

    /// <summary>Whether a jump gets its target from a table, and not from a pointer like a call in the last place.</summary>
    private bool IsSwitch(uint address, ProgramImage image)
    {
        const uint furthest = 512 * 4;
        int? register = null;
        for (var back = address - 4; address - back <= furthest && IsCode(back); back -= 4)
        {
            var word = Read(back, image);
            if (PpcControlFlow.EndsFunction(word)) return false;
            var fields = new PpcWordFields(word);
            if (register is not { } target)
            {
                // mtctr
                if (fields is { PrimaryOpcode: 31, ExtendedOpcode: 467, Spr: 9 }) register = fields.GprField0;
                continue;
            }
            // a nop looks like it writes r0
            if (word == 0x60000000 || !PpcRegisterEffects.MayWriteGpr(word, target)) continue;
            if (fields.PrimaryOpcode != 31) return false;
            if (PpcInstructionPatterns.TryGetOr(word, out var source, out var copy, out var other) && source == other)
            {
                if (copy == target) register = source;
            }
            // lwzx, lbzx, lhzx and lhax read the table, and add puts a target together
            else if (fields.GprField0 == target && fields.ExtendedOpcode is (23 or 87 or 279 or 343 or 266)) return true;
        }
        return false;
    }

    /// <summary>The native that made a function unreachable, or null when the game can still get there.</summary>
    private uint? FindNativeAbove(uint function, HashSet<uint> disabled)
    {
        var seen = new HashSet<uint> { function };
        var queue = new Queue<uint>([function]);
        uint? native = null;
        while (queue.TryDequeue(out var address))
        {
            if (address == _entryPoint || Pointers.Value.Contains(address)) return null;
            // without a caller the game itself never used it
            foreach (var call in Calls.Value[address])
            {
                if (_added.Any(range => range.Contains(call))) return null;
                var owner = _covered.TryGetValue(call, out var covering) ? covering : OwnerOf(call);
                if (owner is { } above && !disabled.Contains(above) &&
                    _natives[above].Any(static other => other.ModOverlay != NativeModOverlay.Wrapper)) native ??= above;
                else if ((owner ?? FunctionOf(call)) is not { } caller) return null;
                else if (seen.Add(caller)) queue.Enqueue(caller);
            }
        }
        return native;
    }

    /// <summary>The branches to each function from outside of it.</summary>
    private Lazy<ILookup<uint, uint>> Calls => _calls ??= new(() => Branches()
        .Where(branch => IsStart(branch.Target) && FunctionOf(branch.Address) != branch.Target)
        .ToLookup(static branch => branch.Target, static branch => branch.Address));
    private Lazy<ILookup<uint, uint>>? _calls;

    /// <summary>
    /// Finds functions behind a native's that the map doesn't have, because the game only jumps to them or
    /// keeps their address somewhere. A pack often puts its own code there as well.
    /// </summary>
    private void AddHiddenStarts()
    {
        bool IsHidden(uint address) => !_covered.ContainsKey(address) && IsCode(address) && !IsStart(address) &&
            StartIndex(address) is >= 0 and var index && _natives.Contains(_starts[index]);
        var targets = Branches().Where(branch => IsHidden(branch.Target) && OwnerOf(branch.Address) != OwnerOf(branch.Target))
            .Select(static branch => branch.Target).ToHashSet();
        var hidden = Pointers.Value.Where(IsHidden).Concat(targets).ToArray();
        _separate.UnionWith(targets);
        _starts = _starts.Concat(hidden).Distinct().Order().ToArray();
    }

    /// <summary>
    /// The native whose function seems to go on until <paramref name="address"/>. Null when the address is in
    /// another function.
    /// </summary>
    private uint? OwnerOf(uint address)
    {
        var nearest = StartIndex(address);
        for (var index = nearest; index >= 0; index--)
        {
            var start = _starts[index];
            if (_natives.Contains(start)) return index == nearest || _open.Contains(start) ? start : null;
            // a start that only a pointer leads to can be a case of a switch
            if (_separate.Contains(start)) return null;
        }
        return null;
    }

    private Lazy<HashSet<uint>> Pointers => _pointers ??= new(ReadPointers);
    private Lazy<HashSet<uint>>? _pointers;

    private IEnumerable<uint> CalledAddresses()
    {
        foreach (var address in Code())
            if (PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, Read(address, _after), out var target))
                yield return target;
    }

    private IEnumerable<(uint Address, uint Target)> Branches()
    {
        foreach (var address in Code())
        {
            var word = Read(address, _after);
            if (PpcControlFlow.TryDecodeRelativeBranchTarget(address, word, out var target) ||
                PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, word, out target) ||
                PpcControlFlow.TryDecodeConditionalRelativeBranchTarget(address, word, out target))
                yield return (address, target);
        }
    }

    /// <summary>Every code address that is somewhere in the game's data or put together by its code.</summary>
    private HashSet<uint> ReadPointers()
    {
        var pointers = new HashSet<uint>();
        for (var offset = 0; offset + 4 <= _image.Memory.Length; offset += 4)
        {
            var value = BinaryPrimitives.ReadUInt32BigEndian(_image.Memory.AsSpan(offset, 4));
            if (value >= MemoryLayout.RamBase) AddWord(_image.MemoryBase + (uint)offset, value);
        }
        foreach (var (address, value) in _changes.Words) AddWord(address, value);
        foreach (var address in Code())
        {
            if (!PpcInstructionPatterns.TryGetLis(Read(address, _after), out var register, out var high)) continue;
            for (var next = address + 4; next - address <= 64 && IsCode(next); next += 4)
            {
                var word = Read(next, _after);
                if (PpcInstructionPatterns.TryGetAddi(word, out _, out var source, out var low) && source == register)
                    Add((high << 16) + (uint)low);
                else if (PpcInstructionPatterns.TryGetOri(word, out source, out _, out var bits) && source == register)
                    Add(high << 16 | bits);
                if (PpcControlFlow.IsReturn(word)) break;
            }
        }
        return pointers;

        void AddWord(uint address, uint value)
        {
            // an instruction can look like an address, so there it has to be the one of a function
            if (_knownStarts.Contains(value) || IsCode(value) && !IsCode(address)) Add(value);
        }

        void Add(uint address)
        {
            if ((address & 3) == 0 && IsCode(address)) pointers.Add(address);
        }
    }

    private IEnumerable<uint> Code()
    {
        foreach (var range in _executable)
            for (var address = range.Start + 3 & ~3u; address + 4 <= range.End; address += 4)
                yield return address;
    }

    private static uint Read(uint address, ProgramImage image) =>
        BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(image.GetOffset(address, 4)));

    private bool IsCode(uint address) => _image.Contains(address, 4) && _executable.Any(range => range.Contains(address));

    private bool IsStart(uint address) => Array.BinarySearch(_starts, address) >= 0;

    private int StartIndex(uint address)
    {
        var index = Array.BinarySearch(_starts, address);
        return index < 0 ? ~index - 1 : index;
    }

    /// <summary>The function around an address. Null in front of the first one.</summary>
    private uint? FunctionOf(uint address) => StartIndex(address) is >= 0 and var index ? _starts[index] : null;

    private string Describe(uint address) =>
        _map?.NameOf(address) is { } name ? $"{name} (0x{address:X8})" : $"the function at 0x{address:X8}";
}
