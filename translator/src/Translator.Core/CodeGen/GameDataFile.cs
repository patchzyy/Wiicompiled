using System.Text;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.CodeGen;

/// <summary>What the runtime knows about a game besides its translated code.</summary>
public sealed record GameDataInputs(
    string GameId,
    BootRegisters Registers,
    DolFile Dol,
    IReadOnlyList<RelImage> Modules,
    GuestSymbolBindings Symbols,
    FunctionMap? Map,
    IReadOnlyCollection<uint> DisabledNatives);

/// <summary>Writes generated/game_data.bin, the GameData of runtime/include/game_data.h.</summary>
public static class GameDataFile
{
    public const string FileName = "game_data.bin";

    private const uint Format = 1;
    private const int HeaderSize = 80;
    private const int IdSize = 8;

    public static void Write(string path, GameDataInputs inputs) =>
        FileOutput.WriteBytesIfChanged(path, Build(inputs));

    internal static byte[] Build(GameDataInputs inputs)
    {
        var id = new byte[IdSize];
        if (inputs.GameId.Length != 6 || !inputs.GameId.All(char.IsAsciiLetterOrDigit))
            throw new InvalidDataException($"'{inputs.GameId}' is not a six-letter game id.");
        Encoding.ASCII.GetBytes(inputs.GameId, id);

        var writer = new RuntimeDataWriter(HeaderSize);
        var images = inputs.Modules.Select(module => writer.Blob(module.Data)).ToArray();
        uint[] Symbols(IEnumerable<(string Name, uint Address)> symbols) =>
            writer.Table(symbols, symbol => [writer.Text(symbol.Name), symbol.Address]);

        uint[] tables =
        [
            .. writer.Table(StartupSections(writer, inputs, images), section =>
                [writer.Text(section.Name), section.Address, .. section.Bytes]),
            .. writer.Table(inputs.Modules.Zip(images), pair => ModuleRow(writer, pair.First, pair.Second)),
            .. Symbols(inputs.Symbols.Missing.OrderBy(symbol => symbol.Address)),
            .. Symbols(inputs.Symbols.Copies),
            .. Symbols(MapSymbols(inputs.Map)),
            .. writer.Table(inputs.DisabledNatives.Order(), address => [address])
        ];
        var registers = inputs.Registers;
        return writer.Finish(
        [
            .. id,
            .. RuntimeDataWriter.Words(
                inputs.Dol.EntryPoint, registers.StackTop, registers.SdaBase, registers.Sda2Base, Format, writer.Position),
            .. RuntimeDataWriter.Words(tables)
        ]);
    }

    // bss needs no section, guest memory starts out as zeros
    private static IEnumerable<(string Name, uint Address, uint[] Bytes)> StartupSections(
        RuntimeDataWriter writer, GameDataInputs inputs, uint[][] images)
    {
        foreach (var section in inputs.Dol.Sections.Where(section => section.Kind != SectionKind.Bss && section.HasData))
            yield return (section.Name, section.VirtualAddress, writer.Blob(section.Data.Span));
        foreach (var module in inputs.Modules.Where(module => module.BranchIsland.Length != 0))
            yield return ("branch island", module.IslandStart, writer.Blob(module.BranchIsland));
        foreach (var (module, image) in inputs.Modules.Zip(images))
            yield return (module.Module.Name, module.BaseAddress, image);
    }

    private static uint[] ModuleRow(RuntimeDataWriter writer, RelImage module, uint[] image) =>
    [
        module.Module.Id,
        module.BaseAddress,
        module.BaseAddress + module.Module.BssOffset,
        module.Range.End,
        module.Module.IsRso ? module.Module.FileSize : 0,
        image[0],
        .. writer.Table(module.ModuleCode, range => [range.Start, range.End])
    ];

    private static IEnumerable<(string Name, uint Address)> MapSymbols(FunctionMap? map) =>
        (map?.Addresses ?? [])
            .Select(address => (Name: map!.NameOf(address), Address: address))
            .Where(symbol => symbol.Name is not null)
            .Select(symbol => (symbol.Name!, symbol.Address));
}
