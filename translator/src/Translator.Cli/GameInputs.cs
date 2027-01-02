using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

/// <summary>The game a command works on. Every part is loaded the first time it is needed, and only once.</summary>
internal sealed class GameInputs
{
    private readonly CommandContext _context;

    /// <summary>The mod of translate --mod.</summary>
    public Lazy<PackTranslation?> Mod { get; }

    public Lazy<DolFile> Dol { get; }
    public Lazy<IReadOnlyList<RelImage>> Rels { get; }
    public Lazy<IReadOnlySet<uint>> DisabledNatives { get; }
    public Lazy<RuntimeNativeIndex> NativeIndex { get; }
    public Lazy<ProgramImage> Image { get; }
    public Lazy<RuntimeNativeFunctionAbiProvider?> DeclaredNativeAbi { get; }

    public GameInputs(CommandContext context)
    {
        _context = context;
        Mod = new Lazy<PackTranslation?>(() => context.Command == "translate" && context.OptionValues.TryGetValue("--mod", out var pack)
            ? new PackTranslation(pack, context.OptionValues.GetValueOrDefault("--program"), context.OptionValues.GetValueOrDefault("--payload"), context.RequireProject(), context.FunctionMap) : null);
        Dol = new Lazy<DolFile>(LoadDol);
        Rels = new Lazy<IReadOnlyList<RelImage>>(LoadRels);
        // the natives a mod needs out of its way. all consumers of the index have to agree on them.
        DisabledNatives = new Lazy<IReadOnlySet<uint>>(FindDisabledNatives);
        NativeIndex = new Lazy<RuntimeNativeIndex>(() => ResolveNativeIndex(
            context.RequireProject().Runtime.NativeRegistrationRoot, context.RequireProject().Runtime.NativeIndex).Without(DisabledNatives.Value));
        Image = new Lazy<ProgramImage>(LoadImage);
        // only gx void stubs declare a trusted guest abi
        DeclaredNativeAbi = new Lazy<RuntimeNativeFunctionAbiProvider?>(() =>
        {
            const string nativeAbiDirectory = "hle/gx/";
            var scopedAddresses = NativeIndex.Value.Registrations
                .Where(registration => registration.SourceFile.StartsWith(nativeAbiDirectory, StringComparison.OrdinalIgnoreCase))
                .Select(static registration => registration.Address)
                .ToHashSet();
            return RuntimeNativeFunctionAbiProvider.FromIndex(NativeIndex.Value, scopedAddresses);
        });
    }

    // the runtime names the guest functions it replaces; the project's map says where they are.
    public RuntimeNativeIndex ResolveNativeIndex(string nativeSourceDirectory, string? indexPath) =>
        RuntimeNativeIndexBuilder.Resolve(nativeSourceDirectory, indexPath, Console.Error, _context.RequireProject().Identity.GameId)
            .WithNativeCallCatalog(nativeSourceDirectory)
            .Bind(_context.FunctionMap);

    private IReadOnlySet<uint> FindDisabledNatives()
    {
        if (Mod.Value is not { } pack) return new HashSet<uint>();
        var loadedProject = _context.RequireProject();
        var patched = new ProgramImageBuilder().Build(Dol.Value, Rels.Value, loadedProject.Memory.Base, loadedProject.Memory.Size);
        var (changes, natives) = pack.Resolve(
            ResolveNativeIndex(loadedProject.Runtime.NativeRegistrationRoot, loadedProject.Runtime.NativeIndex),
            _context.FunctionMap, patched, BuildExecutableRanges());
        // these are written inline, which a patch would not reach
        if (changes.Words.Keys.Any(GuestSaveRestoreThunks.Current.Contains)) GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.None;
        Console.WriteLine($"[translator] {pack.Pack.Name}: {changes.Words.Count:N0} changed word(s) of code, {natives.Disabled.Count:N0} native(s) left out.");
        foreach (var address in natives.Disabled.Order())
            Console.WriteLine($"[translator]   0x{address:X8} {_context.FunctionMap?.NameOf(address)}".TrimEnd());
        foreach (var note in natives.Notes) Console.WriteLine($"[translator]   {note}");
        foreach (var patch in pack.Patched.Skipped)
            Console.WriteLine($"[translator]   The {patch.Kind} patch for {patch.Address} finds nothing to change in this game.");
        return natives.Disabled;
    }

    public List<AddressRange> BuildExecutableRanges()
    {
        var ranges = new List<AddressRange>();
        ranges.AddRange(Dol.Value.Sections.Where(s => s.IsExecutable).Select(s => s.Range));

        ranges.AddRange(Rels.Value.SelectMany(rel => rel.ExecutableRanges));

        return ranges;
    }

    private ProgramImage LoadImage()
    {
        var loadedProject = _context.RequireProject();
        var dol = Dol.Value;
        WriteRuntimeConfig(dol);
        var loaded = new ProgramImageBuilder().Build(dol, Rels.Value, loadedProject.Memory.Base, loadedProject.Memory.Size);
        GuestJumps.Current = _context.FunctionMap is null ? GuestJumps.None : GuestJumps.FromImage(_context.FunctionMap, loaded);
        return loaded;
    }

    // everything the runtime has to know about this game, next to each other in generated/.
    public GuestSymbolBindings WriteRuntimeConfig(DolFile dol)
    {
        var loadedProject = _context.RequireProject();
        var configPath = loadedProject.Output.RuntimeConfig;
        var registers = BootRegisters.Read(dol);
        RuntimeConfigGenerator.WriteConfigHeader(configPath, loadedProject.Identity.GameId, dol.EntryPoint, registers);
        Console.WriteLine(
            $"[translator] Entry 0x{dol.EntryPoint:X8}, stack 0x{registers.StackTop:X8}, " +
            $"r13 0x{registers.SdaBase:X8}, r2 0x{registers.Sda2Base:X8}");

        var generated = Path.GetDirectoryName(configPath)!;
        var symbols = RuntimeConfigGenerator.WriteGuestSymbols(
            Path.Combine(generated, "guest_symbols.inc"), NativeIndex.Value, _context.FunctionMap);
        RuntimeConfigGenerator.WriteTranslatedGuestSymbols(
            Path.Combine(generated, "guest_symbols_translated.inc"), NativeIndex.Value, _context.FunctionMap);
        var missing = symbols.Missing.Select(static symbol => symbol.Name).ToArray();
        if (missing.Length > 0)
            Console.WriteLine($"[translator] Unbound runtime symbols ({missing.Length}): {string.Join(", ", missing)}");
        return symbols;
    }

    private DolFile LoadDol() => Mod.Value?.Patched.Dol ?? DolFile.Load(_context.RequireProject().Inputs.Dol.Path);

    private IReadOnlyList<RelImage> LoadRels()
    {
        var inputs = _context.RequireProject().Inputs;
        if (_context.Command is "translate" or "translate-recursive" && inputs.Rsos.Count != 0 &&
            _context.FunctionMap?.AddressesOf("RSOLocateObject") is not [_, ..])
            throw new InvalidDataException("RSO translation requires RSOLocateObject in the function map. Regenerate the map or add the loader address.");
        if (inputs.Rels.Any(rel => rel.LoadAddress is null) &&
            _context.FunctionMap?.AddressesOf("Link") is not [_, ..])
            Console.Error.WriteLine(
                "[translator] The map does not name Link, the function OSLink and OSLinkFixed call, so the game crashes when it loads a REL.");
        return inputs.Link(Dol.Value);
    }
}
