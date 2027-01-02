using System.Buffers.Binary;
using System.Text;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;

namespace Translator.Tests;

public sealed class GameDataFileTests
{
    private static readonly BootRegisters Registers = new(0x80400000, 0x80300000, 0x80310000);

    /// <summary>A made-up file that the runtime's tests read too.</summary>
    internal static byte[] Fixture(string name) => File.ReadAllBytes(Path.Combine(
        ProjectPathsForTests.FindRepositoryRoot(), "runtime", "tests", "game_data", name));

    [Fact]
    public void LayoutIsTheOneTheRuntimeReads()
    {
        var modules = RelLinker.Link(
            [(SyntheticRelFactory.Load(3, [0x4E800020], [7], bssSize: 0x20), 0x80510000)]);
        var inputs = new GameDataInputs(
            "TEST01", Registers,
            SyntheticDolFactory.Create(0x80004000, 0x80009000, 0x40,
                SyntheticDolFactory.Text(0, 0x80004000, 0x60000000, 0x4E800020),
                SyntheticDolFactory.Data(5, 0x80008000, 1, 2, 3)),
            modules,
            new GuestSymbolBindings(
                [("OS::Run", 0x80004010), ("OS::Missing", 0xF0000000), ("OS::Other", 0xF0010000)],
                [("OS::Run", 0x80004020)]),
            FunctionMap.Parse(["80004020 OS::Run", "80004010 OS::Run", "80004000 __start", "80004030"], "map"),
            [0x80004020, 0x80004010]);

        Assert.Equal(Fixture(GameDataFile.FileName), GameDataFile.Build(inputs));
    }

    [Fact]
    public void BssIsNotStoredOrClearedOverInitializedData()
    {
        var sections = Sections(Build(SyntheticDolFactory.Create(0x80004000, 0x80008000, 0x100,
            SyntheticDolFactory.Data(5, 0x80008020, 0x41, 0x20, 0, 0)), []));

        var section = Assert.Single(sections);
        Assert.Equal((".data", 0x80008020u), (section.Name, section.Address));
        Assert.Equal(new byte[] { 0x41, 0x20, 0, 0 }, section.Bytes);
    }

    /// <summary>Module file names come from the disc, so they can be in any script and repeat.</summary>
    [Fact]
    public void ModulesKeepTheirNamesAndShareTheirBytesWithTheStartupSections()
    {
        var modules = RelLinker.Link(
        [
            (SyntheticRelFactory.Load(3, [0x4E800020], [1], name: "\u30B2"), null),
            (SyntheticRelFactory.Load(4, [0x4E800020], [2], name: "\u30B2"), null)
        ]);
        var file = Build(Dol, modules);

        Assert.Equal([".init", "\u30B2", "\u30B2"], Sections(file).Select(section => section.Name));
        var sections = (int)Word(file, 32);
        var rows = (int)Word(file, 40);
        for (var i = 0; i < 2; i++)
        {
            var image = (int)Word(file, rows + i * 32 + 20);
            Assert.Equal(image, (int)Word(file, sections + (i + 1) * 16 + 8));
            Assert.Equal(modules[i].BaseAddress, Word(file, rows + i * 32 + 4));
            Assert.Equal(modules[i].Data, file.AsSpan(image, modules[i].Data.Length).ToArray());
        }
    }

    [Theory]
    [InlineData("RMC")]
    [InlineData("RMCP0\u00E9")]
    public void RejectsGameIdsTheRuntimeCannotHold(string id)
    {
        var inputs = Inputs(Dol, []) with { GameId = id };
        Assert.Contains(id, Assert.Throws<InvalidDataException>(() => GameDataFile.Build(inputs)).Message);
    }

    private static DolFile Dol =>
        SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Text(0, 0x80004000, 0x4E800020)]);

    internal static byte[] Build(DolFile dol, IReadOnlyList<RelImage> modules) => GameDataFile.Build(Inputs(dol, modules));

    internal static IReadOnlyList<(string Name, uint Address, byte[] Bytes)> Sections(byte[] file)
    {
        var table = (int)Word(file, 32);
        return Enumerable.Range(0, (int)Word(file, 36)).Select(i =>
        {
            var row = table + i * 16;
            var name = file.AsSpan((int)Word(file, row));
            return (Encoding.UTF8.GetString(name[..name.IndexOf((byte)0)]), Word(file, row + 4),
                file.AsSpan((int)Word(file, row + 8), (int)Word(file, row + 12)).ToArray());
        }).ToArray();
    }

    private static uint Word(byte[] file, int offset) => BinaryPrimitives.ReadUInt32LittleEndian(file.AsSpan(offset));

    private static GameDataInputs Inputs(DolFile dol, IReadOnlyList<RelImage> modules) =>
        new("TEST01", Registers, dol, modules, new GuestSymbolBindings([], []), null, []);
}
