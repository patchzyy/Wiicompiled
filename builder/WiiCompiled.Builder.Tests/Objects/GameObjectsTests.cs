using System.Buffers.Binary;
using System.Text;
using WiiCompiled.Builder.Objects;
using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class GameObjectsTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("game-objects-").FullName;
    private readonly string _generated;

    public GameObjectsTests()
    {
        _generated = Path.Combine(_root, "generated");
        Directory.CreateDirectory(Path.Combine(_generated, "build_shards"));
        Directory.CreateDirectory(Path.Combine(_root, "resources"));
        File.WriteAllBytes(GameData, Data(24, 80, 90));
        File.WriteAllBytes(ModData, Mod("Retro Rewind", product: 1));
        File.WriteAllText(Symbols, "// generated\nGUEST_SYMBOL(AIInitDMA, 0x80124000u)\nGUEST_SYMBOL(IOS_Open+0x4, 0xF0010000u)\n");
        foreach (var product in new[] { "WiiCompiled", "RetroRewind" })
        {
            File.WriteAllBytes(Resource(product + ".ico"), Icon(Encoding.ASCII.GetBytes(product), [1, 2, 3]));
            File.WriteAllBytes(Resource(product + ".png"), Encoding.ASCII.GetBytes(product));
        }
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private string GameData => Path.Combine(_generated, "game_data.bin");
    private string ModData => Path.Combine(_generated, "build_shards", "mod_data.bin");
    private string Symbols => Path.Combine(_generated, "guest_symbols.inc");
    private string Resource(string name) => Path.Combine(_root, "resources", name);

    private IReadOnlyList<string> Write(ObjectTarget target, bool mod = false)
    {
        var output = Directory.CreateDirectory(Path.Combine(_root, Guid.NewGuid().ToString("N"))).FullName;
        return GameObjects.Write(new GameObjectRequest(
            _generated, output, target, "1.2.3-beta.4", mod, mod ? "pack.json" : null, Path.Combine(_root, "resources")), default);
    }

    /// <summary>Names that llvm-nm printed for the same source compiled by clang.</summary>
    [Theory]
    [InlineData("AIInitDMA", ObjectTarget.Windows,
        "_ZN11GuestSymbolIXtl15GuestSymbolNameILy10EEtlA10_cLc65ELc73ELc73ELc110ELc105ELc116ELc68ELc77ELc65EEEEE7addressE")]
    [InlineData("AIStopDMA", ObjectTarget.Windows,
        "_ZN11GuestSymbolIXtl15GuestSymbolNameILy10EEtlA10_cLc65ELc73ELc83ELc116ELc111ELc112ELc68ELc77ELc65EEEEE7addressE")]
    [InlineData("A::b", ObjectTarget.Linux,
        "_ZN11GuestSymbolIXtl15GuestSymbolNameILm5EEtlA5_cLc65ELc58ELc58ELc98EEEEE7addressE")]
    [InlineData("A::b", ObjectTarget.MacOSArm64,
        "_ZN11GuestSymbolIXtl15GuestSymbolNameILm5EEtlA5_cLc65ELc58ELc58ELc98EEEEE7addressE")]
    public void Guest_symbols_have_the_names_clang_gives_them(string name, ObjectTarget target, string expected) =>
        Assert.Equal(expected, GuestSymbols.Mangle(name, target));

    [Theory]
    [InlineData(ObjectTarget.Windows)]
    [InlineData(ObjectTarget.Linux)]
    [InlineData(ObjectTarget.LinuxArm64)]
    [InlineData(ObjectTarget.MacOSArm64)]
    public void The_runtime_finds_every_symbol(ObjectTarget target)
    {
        var file = File.ReadAllBytes(Write(target, mod: true)[0]);
        var symbols = target switch
        {
            ObjectTarget.Windows => CoffSymbols(file),
            ObjectTarget.MacOSArm64 => MachOSymbols(file),
            _ => ElfSymbols(file)
        };

        Assert.Equal(symbols["kGameData"], symbols["kGame"]);
        foreach (var (name, path) in new[] { ("kGameData", GameData), ("kModData", ModData) })
        {
            var expected = File.ReadAllBytes(path);
            Assert.Equal(expected, file.AsSpan(symbols[name].File, expected.Length).ToArray());
            Assert.Equal(0, symbols[name].Value % 16);
        }
        Assert.Equal("1.2.3-beta.4\0", Encoding.ASCII.GetString(file, symbols["kMkwSetupVersion"].File, 13));
        foreach (var (name, address) in new[] { ("AIInitDMA", 0x80124000u), ("IOS_Open+0x4", 0xF0010000u) })
        {
            var symbol = symbols[GuestSymbols.Mangle(name, target)];
            Assert.Equal(0, symbol.Value % 4);
            Assert.Equal(address, BinaryPrimitives.ReadUInt32LittleEndian(file.AsSpan(symbol.File)));
        }
        Assert.Equal(target != ObjectTarget.Windows, symbols.ContainsKey("kProductIcon"));
        if (target != ObjectTarget.Windows)
            Assert.Equal("RetroRewind", Encoding.ASCII.GetString(file[symbols["kProductIcon"].File..symbols["kProductIconEnd"].File]));
    }

    [Fact]
    public void Without_a_mod_its_data_is_a_zero_even_when_an_old_file_is_there()
    {
        var file = File.ReadAllBytes(Assert.Single(Write(ObjectTarget.Linux)));
        var symbols = ElfSymbols(file);
        Assert.Equal(0u, BinaryPrimitives.ReadUInt32LittleEndian(file.AsSpan(symbols["kModData"].File)));
        Assert.Equal("WiiCompiled", Encoding.ASCII.GetString(file[symbols["kProductIcon"].File..symbols["kProductIconEnd"].File]));
    }

    [Fact]
    public void Linux_objects_do_not_ask_for_an_executable_stack()
    {
        var file = File.ReadAllBytes(Write(ObjectTarget.Linux)[0]);
        var note = Assert.Single(ElfSections(file), section => section.Name == ".note.GNU-stack");
        Assert.Equal(0ul, note.Flags);
    }

    [Theory]
    [InlineData(false, "WiiCompiled")]
    [InlineData(true, "Retro Rewind")]
    public void Windows_executables_get_an_icon_and_a_version(bool mod, string title)
    {
        var written = Write(ObjectTarget.Windows, mod);
        Assert.Equal(["game_data.obj", "game_resources.obj"], written.Select(Path.GetFileName));
        var file = File.ReadAllBytes(written[1]);
        var resources = Resources(file);

        Assert.Equal([(3, 1), (3, 2), (14, 1), (16, 1)], resources.Select(resource => (resource.Type, resource.Id)));
        Assert.Equal(mod ? "RetroRewind" : "WiiCompiled", Encoding.ASCII.GetString(resources[0].Data));
        Assert.Equal(new byte[] { 1, 2, 3 }, resources[1].Data);

        var group = resources[2].Data;
        Assert.Equal(6 + 2 * 14, group.Length);
        for (var i = 0; i < 2; i++)
        {
            var entry = group.AsSpan(6 + i * 14, 14);
            Assert.Equal(resources[i].Data.Length, BinaryPrimitives.ReadInt32LittleEndian(entry[8..]));
            Assert.Equal(i + 1, BinaryPrimitives.ReadUInt16LittleEndian(entry[12..]));
        }

        var version = resources[3].Data;
        Assert.Equal(version.Length, BinaryPrimitives.ReadUInt16LittleEndian(version));
        // the fixed part follows the padded key
        Assert.Equal(0xFEEF04BDu, BinaryPrimitives.ReadUInt32LittleEndian(version.AsSpan(40)));
        Assert.Equal(0x00010002u, BinaryPrimitives.ReadUInt32LittleEndian(version.AsSpan(48)));
        Assert.Equal(0x00030000u, BinaryPrimitives.ReadUInt32LittleEndian(version.AsSpan(52)));
        var text = Encoding.Unicode.GetString(version);
        Assert.Contains($"FileDescription\0{title}\0", text.Replace("\0\0", "\0"), StringComparison.Ordinal);
        Assert.Contains("1.2.3-beta.4\0", text, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(ObjectTarget.Linux, 62)]
    [InlineData(ObjectTarget.LinuxArm64, 183)]
    public void Linux_objects_name_their_processor(ObjectTarget target, int machine) =>
        Assert.Equal(machine, Short(File.ReadAllBytes(Write(target)[0]), 18));

    [Theory]
    [InlineData(ObjectTarget.Windows)]
    [InlineData(ObjectTarget.Linux)]
    [InlineData(ObjectTarget.LinuxArm64)]
    [InlineData(ObjectTarget.MacOSArm64)]
    public void The_same_input_gives_the_same_bytes(ObjectTarget target) =>
        Assert.Equal(Write(target, mod: true).Select(File.ReadAllBytes), Write(target, mod: true).Select(File.ReadAllBytes));

    public static TheoryData<string, string> BadFiles => new()
    {
        { "game_data.bin", "missing" }, { "game_data.bin", "cut" }, { "game_data.bin", "format" },
        { "mod_data.bin", "missing" }, { "mod_data.bin", "cut" }, { "mod_data.bin", "format" },
        { "guest_symbols.inc", "missing" }, { "guest_symbols.inc", "cut" },
        { "RetroRewind.ico", "missing" }, { "RetroRewind.ico", "cut" }
    };

    [Theory]
    [MemberData(nameof(BadFiles))]
    public void Bad_input_names_the_file(string name, string problem)
    {
        var path = Directory.GetFiles(_root, name, SearchOption.AllDirectories).Single();
        var bytes = File.ReadAllBytes(path);
        if (problem == "format") bytes[name == "game_data.bin" ? 24 : 0]++;
        if (problem == "missing") File.Delete(path);
        else File.WriteAllBytes(path, problem == "cut" ? bytes[..^2] : bytes);

        Assert.Contains(name, Assert.Throws<InvalidDataException>(() => Write(ObjectTarget.Windows, mod: true)).Message);
    }

    // a file with nothing but its format and size
    private static byte[] Data(int formatAt, int header, int size)
    {
        var file = Enumerable.Range(0, size).Select(i => i < header ? (byte)0 : (byte)i).ToArray();
        BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(formatAt), 1);
        BinaryPrimitives.WriteInt32LittleEndian(file.AsSpan(formatAt + 4), size);
        return file;
    }

    private static byte[] Mod(string title, uint product)
    {
        const int header = 96;
        var file = Data(0, header, header + title.Length + 1);
        BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(8), product);
        BinaryPrimitives.WriteInt32LittleEndian(file.AsSpan(12), header);
        Encoding.ASCII.GetBytes(title + '\0').CopyTo(file, header);
        return file;
    }

    private static byte[] Icon(params byte[][] images)
    {
        using var stream = new MemoryStream();
        using var writer = new BinaryWriter(stream);
        writer.Write(0x00010000);
        writer.Write((ushort)images.Length);
        var offset = 6 + images.Length * 16;
        foreach (var image in images)
        {
            writer.Write(0x00002020);
            writer.Write(0x00200001);
            writer.Write(image.Length);
            writer.Write(offset);
            offset += image.Length;
        }
        foreach (var image in images) writer.Write(image);
        writer.Flush();
        return stream.ToArray();
    }

    private static int Int(byte[] file, int offset) => BinaryPrimitives.ReadInt32LittleEndian(file.AsSpan(offset));
    private static int Short(byte[] file, int offset) => BinaryPrimitives.ReadUInt16LittleEndian(file.AsSpan(offset));
    private static int Long(byte[] file, int offset) => checked((int)BinaryPrimitives.ReadInt64LittleEndian(file.AsSpan(offset)));
    private static string Name(byte[] file, int offset) =>
        Encoding.ASCII.GetString(file, offset, Array.IndexOf(file, (byte)0, offset) - offset);

    private static (string Name, int Value, int Section)[] CoffSymbolTable(byte[] file)
    {
        Assert.Equal(0x8664, Short(file, 0));
        var table = Int(file, 8);
        var count = Int(file, 12);
        var strings = table + count * 18;
        Assert.Equal(file.Length, strings + Int(file, strings));
        return Enumerable.Range(0, count).Select(i =>
        {
            var entry = table + i * 18;
            var name = Int(file, entry) == 0
                ? Name(file, strings + Int(file, entry + 4))
                : Encoding.ASCII.GetString(file, entry, 8).TrimEnd('\0');
            return (name, Int(file, entry + 8), Short(file, entry + 12));
        }).ToArray();
    }

    private static Dictionary<string, (int File, int Value)> CoffSymbols(byte[] file) => CoffSymbolTable(file)
        .ToDictionary(symbol => symbol.Name, symbol => (Int(file, 20 + (symbol.Section - 1) * 40 + 20) + symbol.Value, symbol.Value));

    private static (string Name, int Type, ulong Flags, int Offset, int Size)[] ElfSections(byte[] file)
    {
        Assert.Equal(new byte[] { 0x7F, (byte)'E', (byte)'L', (byte)'F', 2, 1, 1 }, file[..7]);
        var headers = Long(file, 40);
        var names = Long(file, headers + Short(file, 62) * 64 + 24);
        return Enumerable.Range(0, Short(file, 60)).Select(i => headers + i * 64).Select(header => (
            Name(file, names + Int(file, header)), Int(file, header + 4), (ulong)Long(file, header + 8),
            Long(file, header + 24), Long(file, header + 32))).ToArray();
    }

    private static Dictionary<string, (int File, int Value)> ElfSymbols(byte[] file)
    {
        var sections = ElfSections(file);
        var symbols = sections.Single(section => section.Type == 2);
        var strings = sections.Single(section => section.Name == ".strtab").Offset;
        return Enumerable.Range(1, symbols.Size / 24 - 1).Select(i => symbols.Offset + i * 24).ToDictionary(
            entry => Name(file, strings + Int(file, entry)),
            entry => (sections[Short(file, entry + 6)].Offset + Long(file, entry + 8), Long(file, entry + 8)));
    }

    private static Dictionary<string, (int File, int Value)> MachOSymbols(byte[] file)
    {
        Assert.Equal([unchecked((int)0xFEEDFACF), 0x0100000C, 0, 1], new[] { 0, 4, 8, 12 }.Select(offset => Int(file, offset)));
        var commands = new Dictionary<int, int>();
        var next = 32;
        for (var i = 0; i < Int(file, 16); i++, next += Int(file, next + 4)) commands.Add(Int(file, next), next);
        Assert.Equal(32 + Int(file, 20), next);

        var section = commands[0x19] + 72;
        Assert.Equal(("__const", "__TEXT"), (Name(file, section), Name(file, section + 16)));
        Assert.Equal(1, Int(file, commands[0x32] + 8));
        Assert.Equal(0xC0000, Int(file, commands[0x32] + 12));
        var table = commands[2];
        var (symbols, strings) = (Int(file, table + 8), Int(file, table + 16));
        Assert.Equal(file.Length, strings + Int(file, table + 20));
        return Enumerable.Range(0, Int(file, table + 12)).Select(i => symbols + i * 16).ToDictionary(entry =>
        {
            Assert.Equal((0x0F, 1), (file[entry + 4], file[entry + 5]));
            var name = Name(file, strings + Int(file, entry));
            Assert.Equal('_', name[0]);
            return name[1..];
        }, entry => (Int(file, section + 48) + Long(file, entry + 8), Long(file, entry + 8)));
    }

    // follows the folders like windows does, with the relocations a linker would apply
    private static List<(int Type, int Id, byte[] Data)> Resources(byte[] file)
    {
        Assert.Equal([".rsrc$01", ".rsrc$02"], new[] { 20, 60 }.Select(header => Encoding.ASCII.GetString(file, header, 8)));
        var tree = Int(file, 20 + 20);
        var data = Int(file, 60 + 20);
        var symbols = CoffSymbolTable(file);
        var relocations = Enumerable.Range(0, Short(file, 20 + 32)).Select(i => Int(file, 20 + 24) + i * 10).ToDictionary(
            entry => Int(file, entry),
            entry =>
            {
                Assert.Equal(3, Short(file, entry + 8));
                var symbol = symbols[Int(file, entry + 4)];
                Assert.Equal(2, symbol.Section);
                return symbol.Value;
            });
        IEnumerable<(int Id, int Offset)> Entries(int folder) => Enumerable.Range(0, Short(file, tree + folder + 14))
            .Select(i => tree + folder + 16 + i * 8)
            .Select(entry => (Int(file, entry), Int(file, entry + 4)));

        var found = new List<(int, int, byte[])>();
        foreach (var type in Entries(0))
        foreach (var id in Entries(type.Offset & 0x7FFFFFFF))
        {
            var language = Assert.Single(Entries(id.Offset & 0x7FFFFFFF));
            Assert.Equal(0x409, language.Id);
            var start = data + relocations[language.Offset];
            found.Add((type.Id, id.Id, file.AsSpan(start, Int(file, tree + language.Offset + 4)).ToArray()));
        }
        Assert.Equal(relocations.Count, found.Count);
        return found;
    }
}
