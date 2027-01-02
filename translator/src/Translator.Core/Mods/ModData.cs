using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.Mods;

public sealed record ModWrite(string Name, uint Address, ReadOnlyMemory<byte> Data);

public sealed record ModZero(uint Address, uint Size);

/// <summary>
/// Replaces the bits of <paramref name="Mask"/> in a big-endian value of 1, 2 or 4 bytes, and only
/// when memory holds <paramref name="Expected"/> if that is given.
/// </summary>
public sealed record ModPatch(uint Address, int Width, uint Value, uint Mask = uint.MaxValue, uint? Expected = null);

public sealed record ModRange(uint Start, uint End, string Name);

/// <summary>A guest function called with r3 = <paramref name="Argument"/>, which has to return <paramref name="Expected"/>.</summary>
public sealed record ModInitCall(uint Address, uint Argument, uint Expected, string Name);

/// <summary>A module as it is on the disc, before it was linked at <paramref name="Home"/>.</summary>
public sealed record ModOriginal(uint Home, ReadOnlyMemory<byte> Data);

/// <summary>The numbers of RuntimeProduct::Kind.</summary>
public enum ModProductKind : uint
{
    BaseGame,
    RetroRewind
}

public sealed record ModProduct(ModProductKind Kind, string DisplayName, IReadOnlyList<string> RequiredDiscFiles)
{
    public static readonly ModProduct Base = new(ModProductKind.BaseGame, "WiiCompiled", []);

    // pulsar loads these from the disc root, with the unsuffixed ui archive as the default.
    public static readonly ModProduct RetroRewind =
        new(ModProductKind.RetroRewind, "Retro Rewind", ["/ReplacedAssets.szs", "/UIAssets.szs"]);
}

/// <summary>
/// Everything a mod changes besides translated code. The runtime applies <see cref="Writes"/>,
/// <see cref="Zeros"/> and <see cref="Patches"/> in that order, each in list order, before the
/// executable ranges are guarded. Written as the ModData of runtime/include/game_data.h.
/// </summary>
public sealed class ModData
{
    public const string FileName = "mod_data.bin";

    private const uint Format = 1;
    private const int HeaderSize = 96;

    /// <summary>The name of the mod in messages.</summary>
    public required string Name { get; init; }

    /// <summary>What the executable calls itself, null for the normal product.</summary>
    public ModProduct? Product { get; init; }

    /// <summary>
    /// Waits until the game has linked its modules, which a mod that patches or calls them needs.
    /// Otherwise everything is in place before the game's entry point runs.
    /// </summary>
    public bool AfterModules { get; init; }

    public List<ModWrite> Writes { get; } = [];
    public List<ModZero> Zeros { get; } = [];
    public List<ModPatch> Patches { get; } = [];
    public List<ModRange> ExecutableRanges { get; } = [];
    private readonly List<ModRange> _moduleCode = [];
    public List<ModRange> Reservations { get; } = [];

    /// <summary>Tables of guest function pointers that run after the game's own constructors.</summary>
    public List<ModZero> Constructors { get; } = [];
    public List<ModInitCall> InitCalls { get; } = [];
    public List<ModOriginal> Originals { get; } = [];

    /// <summary>
    /// What the runtime needs to notice changes to the game's own code: everything in the program from
    /// its first translated function on, and what <see cref="AddModules"/> adds.
    /// </summary>
    public void AddGame(DolFile dol, IReadOnlyList<RelImage> modules, IReadOnlyCollection<uint> functions)
    {
        foreach (var section in dol.ExecutableSections.Where(section => section.Size != 0))
        {
            var inside = functions.Where(section.Range.Contains).ToArray();
            if (inside.Length != 0)
                ExecutableRanges.Add(new ModRange(inside.Min(), section.Range.End, $"main.dol:{section.Name}"));
        }
        AddModules(modules);
    }

    /// <summary>
    /// The branch islands the translator made for the modules, and the modules as they are on the disc.
    /// The runtime guards a module's own code when the game loads it, and compares that file first.
    /// </summary>
    public void AddModules(IReadOnlyList<RelImage> modules)
    {
        foreach (var module in modules)
        {
            if (module.BranchIsland.Length != 0)
                ExecutableRanges.Add(new ModRange(module.IslandRange.Start, module.IslandRange.End, "branch island"));
            _moduleCode.AddRange(module.ModuleCode.Select(range =>
                new ModRange(range.Start, range.End, module.Module.Name)));
            Originals.Add(new ModOriginal(module.BaseAddress, module.Module.OriginalBytes));
        }
    }

    public void Write(string path) => FileOutput.WriteBytesIfChanged(path, Build());

    internal byte[] Build()
    {
        TranslatedCodeRanges.Validate(ExecutableRanges.Concat(_moduleCode));
        var writer = new RuntimeDataWriter(HeaderSize);
        var product = Product ?? ModProduct.Base;
        uint[] Ranges(IEnumerable<ModRange> ranges) =>
            writer.Table(ranges, range => [range.Start, range.End, writer.Text(range.Name)]);
        uint[] Spans(IEnumerable<ModZero> spans) =>
            writer.Table(spans, span => [span.Address, checked(span.Address + span.Size)]);

        uint[] fields =
        [
            (uint)product.Kind,
            writer.Text(product.DisplayName),
            writer.Text(Name),
            AfterModules ? 1u : 0u,
            .. writer.Table(product.RequiredDiscFiles, file => [writer.Text(file)]),
            .. writer.Table(Writes, write => [writer.Text(write.Name), write.Address, .. writer.Blob(write.Data.Span)]),
            .. Spans(Zeros),
            .. writer.Table(Patches, PatchRow),
            .. Ranges(ExecutableRanges),
            .. Ranges(Reservations),
            .. Spans(Constructors),
            .. writer.Table(InitCalls, call => [call.Address, call.Argument, call.Expected, writer.Text(call.Name)]),
            .. writer.Table(Originals, original => [original.Home, .. writer.Blob(original.Data.Span)])
        ];
        return writer.Finish([.. RuntimeDataWriter.Words(Format, writer.Position), .. RuntimeDataWriter.Words(fields)]);
    }

    private static uint[] PatchRow(ModPatch patch)
    {
        if (patch.Width is not (1 or 2 or 4))
            throw new InvalidDataException($"The patch at 0x{patch.Address:X8} is {patch.Width} bytes wide.");
        var all = uint.MaxValue >> (32 - patch.Width * 8);
        return
        [
            patch.Address, (uint)patch.Width, patch.Value & all, patch.Mask & all,
            patch.Expected is null ? 0u : 1u, (patch.Expected ?? 0) & all
        ];
    }
}
