using System.Buffers.Binary;
using System.Text;
using Translator.Cli.Configuration;
using Translator.Core.Loading;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using Xunit;

namespace Translator.Tests;

public sealed class NewGameTests
{
    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void BuildsAProjectFromDiscFilesWithoutReplacingAssets(bool partitioned)
    {
        using var workspace = StepProvenanceWorkspace.Create(prepare: false);
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        workspace.RunChecked(["make-signatures", "--project", workspace.Project]);
        var catalog = Path.Combine(workspace.Root, "translator", "src", "Translator.Core", "NewGame", "Signatures.jsonl");
        Assert.Equal("caller", Assert.Single(SdkSignature.Read(catalog)).Name);

        var disc = Path.Combine(workspace.Root, "disc");
        var data = partitioned ? Path.Combine(disc, "DATA") : disc;
        var sys = Directory.CreateDirectory(Path.Combine(data, "sys")).FullName;
        var header = new byte[0x60];
        "TEST01"u8.CopyTo(header);
        Encoding.ASCII.GetBytes("Game: #1").CopyTo(header, 0x20);
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), header);
        File.Copy(workspace.Dol, Path.Combine(sys, "main.dol"));
        File.WriteAllBytes(workspace.Dol, [42]);
        var files = Directory.CreateDirectory(Path.Combine(data, "files", "modules")).FullName;
        var module = new byte[0x60];
        void Word(int offset, uint word) => BinaryPrimitives.WriteUInt32BigEndian(module.AsSpan(offset), word);
        Word(0, 1);
        Word(0x0C, 2);
        Word(0x10, 0x48);
        module[0x30] = 1;
        Word(0x34, 4);
        Word(0x50, 0x59);
        Word(0x54, 8);
        Word(0x58, 0x60000000);
        Word(0x5C, 0x4E800020);
        var compressed = new List<byte> { 0x11, (byte)module.Length, 0, 0 };
        foreach (var group in module.Chunk(8))
        {
            compressed.Add(0);
            compressed.AddRange(group);
        }
        File.WriteAllBytes(Path.Combine(files, "engine.rel.LZ"), compressed.ToArray());
        File.WriteAllBytes(Path.Combine(files, "compressed.REL"), "Yay0"u8.ToArray());
        var resource = Path.Combine(files, "menu.rel");
        byte[] chunk = [.. "RELO"u8, 0, 0, 0, 64, 0, 0, 0, 12, 0x44, 0x33, 0x22, 0x11, .. "INFO"u8, .. new byte[44]];
        File.WriteAllBytes(resource, [.. chunk, .. chunk]);

        string[] args = partitioned ? ["new-game", disc, "--name", "the game"] : ["new-game", disc];
        var run = workspace.RunChecked(args);
        Assert.Contains("compressed.REL", run.Error);
        var directory = Path.Combine(workspace.Root, "projects", partitioned ? "the game" : "test01");
        var project = TranslationProjectConfig.Load(Path.Combine(directory, "recomp.yml"));
        Assert.StartsWith("# Game: #1\n", File.ReadAllText(project.SourcePath));
        Assert.Equal("TEST01", project.Identity.GameId);
        Assert.Equal(ChecksumUtilities.Sha256HexOfFile(Path.Combine(sys, "main.dol")), project.Inputs.Dol.Sha256);
        var rel = Assert.Single(project.Inputs.Rels);
        Assert.Equal(Path.Combine(directory, "Assets", "modules", "engine.rel"), rel.Path);
        Assert.Null(rel.LoadAddress);
        Assert.Equal(ChecksumUtilities.Sha256Hex(module), rel.Sha256);
        var map = FunctionMap.Load(project.FunctionMapPath);
        Assert.Equal("caller", map.NameOf(0x80004000));
        Assert.True(map.Contains(MemoryLayout.RelHomes + 0x5C));
        Assert.Equal(2, Directory.GetFiles(directory).Length);
        Assert.Equal(new byte[] { 42 }, File.ReadAllBytes(workspace.Dol));
        Assert.Equal(Path.Combine(directory, "Assets", "main.dol"), project.Inputs.Dol.Path);
        Assert.Equal(module, File.ReadAllBytes(rel.Path));
        Assert.False(File.Exists(Path.Combine(directory, "Assets", "modules", "menu.rel")));

        File.WriteAllBytes(resource, [.. chunk, .. chunk[..^1]]);
        var malformed = workspace.Run(["new-game", disc, "--name", "malformed"]);
        Assert.NotEqual(0, malformed.ExitCode);
        Assert.Contains("not a usable .rel", malformed.Error);

        workspace.RunChecked(["translate", "--project", project.SourcePath, "--threads", "1"]);
        foreach (var output in new[] { "build_shards/fastgen.tsv", "game_data.bin", "dsp_programs.cpp", "guest_symbols.inc",
                     "guest_symbols_translated.inc", "RuntimeConfig.h" })
            Assert.True(File.Exists(Path.Combine(workspace.Root, "generated", output)), output);

        var staged = Directory.CreateDirectory(Path.Combine(workspace.Root, "projects", "staged")).FullName;
        var manifest = Path.Combine(staged, "recomp.yml");
        File.Copy(project.SourcePath, manifest);
        var fallback = TranslationProjectConfig.Parse(manifest);
        Assert.Equal(workspace.Dol, fallback.Inputs.Dol.Path);
        Assert.Equal(Path.Combine(workspace.Root, "Assets", "modules", "engine.rel"), Assert.Single(fallback.Inputs.Rels).Path);
        Assert.NotEqual(0, workspace.Run(args).ExitCode);
        Assert.NotEqual(0, workspace.Run(["new-game", disc, "--name", "../outside"]).ExitCode);
    }

    [Fact]
    public void DecodesOverlappingRunsAndRejectsBadDistancesAndLengths()
    {
        byte[] abc = "abcabcabc"u8.ToArray();
        Assert.Equal(abc, RelCompression.Decode([0x10, 9, 0, 0, 0x10, 97, 98, 99, 0x30, 2]));
        Assert.Equal(abc, RelCompression.Decode([0x11, 9, 0, 0, 0x10, 97, 98, 99, 0x50, 2]));
        Assert.Equal(abc, RelCompression.Decode([.. "Yaz0"u8, 0, 0, 0, 9, .. new byte[8], 0xE0, 97, 98, 99, 0x40, 2]));
        Assert.Equal(new byte[18], RelCompression.Decode([0x11, 18, 0, 0, 0x40, 0, 0, 0, 0]));
        Assert.Equal(new byte[274], RelCompression.Decode([0x11, 18, 1, 0, 0x40, 0, 0x10, 0, 0, 0]));
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([0x10, 4, 0, 0, 0x80, 0, 0]));
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([0x11, 2, 0, 0, 0x40, 0, 0x20, 0]));
        Assert.Throws<InvalidDataException>(() => RelCompression.Decode([0x11, 3, 0, 0, 0, 1]));
    }

    [Fact]
    public void RecoversRelocatedDataAndUsesTheCallerToChooseBetweenEqualBodies()
    {
        var map = FunctionMap.Parse([
            "80004000 start", "80004010 caller", "80004034 leaf", "8000403c other",
            "80010010 first", "80010014 second", "80010018 third", "8001001c fourth", "80010020 fifth"
        ], "source");
        var source = Image(1, 0x10, 0x48000009);
        var signatures = SdkSignature.Generate(source, map, ["caller", "leaf"], []).ToArray();
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(Image(2, 0x30, 0x48000011), signatures), "target");

        Assert.Equal("caller", result.NameOf(0x80004010));
        Assert.Equal("leaf", result.NameOf(0x8000403c));
        Assert.Null(result.NameOf(0x80004034));
        Assert.Equal("first", result.NameOf(0x80020030));
        Assert.Equal("second", result.NameOf(0x80020034));
        Assert.Equal("third", result.NameOf(0x80020038));
        Assert.Equal("fourth", result.NameOf(0x8002003c));
        Assert.Equal("fifth", result.NameOf(0x80020040));
        Assert.True(result.Contains(0x80004044));
    }

    [Fact]
    public void ReadingTheProgramCounterDoesNotSplitAFunction()
    {
        var image = SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
                0x7C0802A6, 0x48000005, 0x7C6802A6, 0x7C0803A6, 0x4E800020)
        ]);
        var map = FunctionMap.Parse(["80004010 reader"], "source");
        var signatures = SdkSignature.Generate(image, map, ["reader"], []);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(image, signatures), "target");

        Assert.Equal("reader", result.NameOf(0x80004010));
        Assert.False(result.Contains(0x80004018));
    }

    [Fact]
    public void AMatchedCallerNamesACalleeWithDifferentCode()
    {
        var source = Image(1, 0x10, 0x48000009);
        var map = FunctionMap.Parse(["80004010 caller", "80004034 leaf", "8000403c other"], "source");
        var signatures = SdkSignature.Generate(source, map, ["caller", "leaf"], []).ToArray();
        var changed = signatures.Select(s => s.Name == "leaf" ? s with { Hash = new string('0', 32) } : s);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(source, changed), "target");
        Assert.Equal("leaf", result.NameOf(0x80004034));
    }

    [Theory]
    [InlineData(0x48000FD5u)] // data section
    [InlineData(0x48000201u)] // outside the image
    [InlineData(0x4BFFFFE5u)] // caller itself
    [InlineData(0x48000021u)] // zero padding
    public void RejectsACallerWhoseNamedCalleeIsNotSeparateCode(uint call)
    {
        var map = FunctionMap.Parse(["80004010 caller", "80004034 leaf", "8000403c other"], "source");
        var signatures = SdkSignature.Generate(Image(1, 0x10, 0x48000009), map, ["caller"], []);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(Image(1, 0x10, call), signatures), "target");

        Assert.Empty(result.AddressesOf("caller"));
        Assert.Empty(result.AddressesOf("leaf"));
    }

    [Theory]
    [InlineData(false, true)]
    [InlineData(true, true)]
    [InlineData(false, false)]
    public void ASharedCallTargetDisambiguatesWrappersOnlyWhenCallersAgree(bool conflict, bool named)
    {
        static DolFile Program(uint value) => SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
                0x38600001, 0x38800002, 0x38A00003, 0x4800001D, 0x4E800020,
                0x38600004, 0x38800005, 0x38A00006, 0x48000009, 0x4E800020,
                0x38600000 + value, 0x4E800020)
        ]);
        var map = FunctionMap.Parse(["80004010 caller", "80004024 reader", "80004038 read"], "source");
        var signatures = SdkSignature.Generate(Program(7), map, ["caller", "reader"], []).ToList();
        var reader = Assert.Single(signatures, s => s.Name == "reader");
        if (!named) reader.Calls.Clear();
        signatures.Add(reader with { Name = "writer", Calls = new() { [3] = "write" } });
        if (conflict)
        {
            var caller = Assert.Single(signatures, s => s.Name == "caller");
            signatures.Add(caller with { Calls = new() { [3] = "write" } });
        }
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(Program(8), signatures), "target");

        Assert.Equal(conflict ? null : "read", result.NameOf(0x80004038));
        Assert.Equal(named && !conflict ? "reader" : null, result.NameOf(0x80004024));
        Assert.Empty(result.AddressesOf("writer"));
        Assert.Empty(result.AddressesOf("write"));
    }

    [Fact]
    public void LeavesAmbiguousFunctionsAndTheirDataUnnamed()
    {
        var image = Image(1, 0x10, 0x48000009);
        var source = FunctionMap.Parse(["80004034 leaf", "8000403c copy", "80010010 global"], "source");
        var signatures = SdkSignature.Generate(image, source, ["leaf"], []);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(image, signatures), "target");
        Assert.Empty(result.AddressesOf("leaf"));
        Assert.Empty(result.AddressesOf("global"));
        Assert.True(result.Contains(0x80004034));
        Assert.True(result.Contains(0x8000403c));
    }

    [Fact]
    public void RelocationMustPreserveWhichAccessesShareAGlobal()
    {
        static DolFile Program(uint read, uint write) => SyntheticDolFactory.Create(0x80004000, 0x80010000, 0x100,
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA08001, 0x4E800020,
                0x806D0000 + read, 0x908D0000 + write, 0x38800000, 0x38A00000, 0x4E800020));
        var map = FunctionMap.Parse(["80004010 setter", "80010010 first", "80010014 second"], "source");
        var same = SdkSignature.Generate(Program(0x10, 0x10), map, ["setter"], []);
        var separate = SdkSignature.Generate(Program(0x10, 0x14), map, ["setter"], []);

        FunctionMap Match(uint write, IEnumerable<SdkSignature> signatures) =>
            FunctionMap.Parse(SdkMatcher.CreateMap(Program(0x30, write), signatures), "target");
        Assert.Equal("first", Match(0x30, same).NameOf(0x80010030));
        Assert.Equal("second", Match(0x34, separate).NameOf(0x80010034));
        Assert.Empty(Match(0x34, same).AddressesOf("setter"));
        Assert.Empty(Match(0x30, separate).AddressesOf("setter"));
    }

    [Fact]
    public void RecoversLinkedDataPointersWhenAModuleMoves()
    {
        static DolFile Program(uint high) => SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408002, 0x3DA00000 + high, 0x4E800020,
                0x806D0084, 0x80630000, 0x38800000, 0x38A00000, 0x4E800020)
        ]);
        var module = RelFile.Parse("sdk.rel", SyntheticRelFactory.CreateBytes(1, [0x4E800020], [0, 0], relocations:
        [
            new(1, RelocationType.R_PPC_ADDR32, SyntheticRelFactory.Data, 0, SyntheticRelFactory.Data, 4)
        ]));
        var map = FunctionMap.Parse(["80004010 reader", "80500084 pointer", "80500088 global"], "source");
        var signatures = SdkSignature.Generate(Program(0x8050), map, ["reader"], [module.BuildImage(0x80500000)]);
        var lines = SdkMatcher.CreateMap(Program(0x8060), signatures, [module.BuildImage(0x80600000)]);
        var result = FunctionMap.Parse(lines, "target");

        Assert.Equal("pointer", result.NameOf(0x80600084));
        Assert.Equal("global", result.NameOf(0x80600088));
    }

    [Fact]
    public void RsoLoaderMustMatchOneFunctionInTheDol()
    {
        uint[] fields = [0x0C, 0x10, 0x30, 0x38, 0x40, 0x48, 0x4C, 0x54, 0x24, 0x28, 0x2C];
        uint[] loader = [0x9421FFF0, 0x98030023, .. fields.SelectMany(field =>
            new[] { 0x80030000 | field, 0x90030000 | field }), 0x38210010, 0x4E800020];
        // the preceding wrapper tail-calls the loader. a module in a dol gap has its own copy.
        var dol = SyntheticDolFactory.Create(0x80004000, sections:
        [
            SyntheticDolFactory.Text(0, 0x80004000, [0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
                0x9421FFF0, 0x38210010, 0x48000004, .. loader]),
            SyntheticDolFactory.Data(0, 0x80006000, 0, 0, 0, 0)
        ]);
        var copy = RelFile.Parse("copy.rel", SyntheticRelFactory.CreateBytes(1, loader, [0]));
        var module = new byte[0x6C];
        void Word(int offset, uint value) => BinaryPrimitives.WriteUInt32BigEndian(module.AsSpan(offset), value);
        Word(8, 2);
        Word(0x0C, 0x58);
        module[0x20] = 1;
        Word(0x60, 0x68);
        Word(0x64, 4);
        Word(0x68, 0x4E800020);
        var rels = RsoLinker.Link(dol, [(copy, 0x80005000)], [("stub.rso", module)], []);
        var map = FunctionMap.Parse(SdkMatcher.CreateMap(dol, [], rels), "target");

        Assert.Equal(0x8000401Cu, Assert.Single(map.AddressesOf("RSOLocateObject")));
    }

    [Fact]
    public void FindsAnUnoptimizedRsoLoaderButNotItsUnlinkTwin()
    {
        uint[] fields = [0x0C, 0x10, 0x30, 0x38, 0x40, 0x48, 0x4C, 0x54, 0x24, 0x28, 0x2C];
        // the object is copied to r31, and add or subf moves each field
        uint[] Rebase(uint op) => [0x9421FFF0, 0x7C7F1B78, 0x981F0023, .. fields.SelectMany(field =>
            new[] { 0x801F0000 | field, op, 0x901F0000 | field }), 0x4E800020];

        Assert.True(SdkMatcher.IsRsoLocate(Rebase(0x7C00FA14)));
        Assert.False(SdkMatcher.IsRsoLocate(Rebase(0x60000000)));
        Assert.False(SdkMatcher.IsRsoLocate(Rebase(0x7C1F0050)));
        Assert.True(SdkMatcher.IsRsoLocate(Rebase(0x7C1F0050), undo: true));
        Assert.False(SdkMatcher.IsRsoLocate(Rebase(0x7C00FA14), undo: true));
        Assert.False(SdkMatcher.IsRsoLocate(Rebase(0x7C1F0051))); // subf.
        var loader = Rebase(0x7C00FA14);
        Assert.True(SdkMatcher.IsRsoLocate([loader[0], 0x7C7D1B78, 0x7FBFEB78, .. loader[2..]]));
        loader[1] = 0x3BE30000; // addi r31,r3,0
        Assert.True(SdkMatcher.IsRsoLocate(loader));
        loader[1] = 0x7C9F2378; // mr r31,r4
        Assert.False(SdkMatcher.IsRsoLocate(loader));
    }

    [Theory]
    [InlineData(0x3BFF0000u)] // addi
    [InlineData(0x33FF0000u)] // addic
    [InlineData(0x37FF0000u)] // addic.
    [InlineData(0x63FF0000u)] // ori
    public void TracksNonvolatileBasesAcrossCallsAndDelayedStackFrames(uint formAddress)
    {
        DolFile Program(uint high, uint low) => SyntheticDolFactory.Create(0x80004000,
            0x80000000 + (high << 16), 0x100, SyntheticDolFactory.Text(0, 0x80004000,
            0x3C208001, 0x3C408002, 0x3DA08003, 0x4E800020,
            0x3FE08000 + high, 0x9421FFF0, 0x48000101, formAddress + low,
            0x48000201, 0x387F0008, 0x38210010, 0x4E800020));
        var map = FunctionMap.Parse(["80004010 reader", "80010010 first", "80010018 second"], "source");
        var signatures = SdkSignature.Generate(Program(1, 0x10), map, ["reader"], []);
        var result = FunctionMap.Parse(SdkMatcher.CreateMap(Program(2, 0x30), signatures), "target");
        Assert.Equal("reader", result.NameOf(0x80004010));
        Assert.Equal("first", result.NameOf(0x80020030));
        Assert.Equal("second", result.NameOf(0x80020038));
    }

    private static readonly uint[] Prologue = [0x3C208001, 0x3C408002, 0x3DA08003];

    // calls to targets, given as words from the start of the function they are in
    private static DolFile Functions(params uint[][] functions)
    {
        var words = new List<uint>(Prologue);
        var starts = new List<int>();
        var at = Prologue.Length + functions.Length + 1;
        foreach (var function in functions)
        {
            starts.Add(at);
            at += function.Length;
        }
        foreach (var start in starts) words.Add(Branch(words.Count, start));
        words.Add(0x4E800020);
        // a call is written as the number of the function it goes to
        foreach (var function in functions)
            foreach (var word in function)
                words.Add(word < (uint)functions.Length ? Branch(words.Count, starts[(int)word]) : word);
        return SyntheticDolFactory.Create(0x80004000, sections: [SyntheticDolFactory.Text(0, 0x80004000, words.ToArray())]);

        static uint Branch(int from, int to) => 0x48000001u | (uint)((to - from) * 4) & 0x03FFFFFC;
    }

    private static uint AddressOf(uint[][] functions, int index) =>
        0x80004000u + 4 * (uint)(Prologue.Length + functions.Length + 1 + functions.Take(index).Sum(f => f.Length));

    private static FunctionMap MatchFunctions(uint[][] source, string[] names, uint[][] target)
    {
        var map = FunctionMap.Parse(names.Select((name, i) => $"{AddressOf(source, i):x8} {name}"), "source");
        var signatures = SdkSignature.Generate(Functions(source), map, names.Where(name => !name.StartsWith("other")), []);
        return FunctionMap.Parse(SdkMatcher.CreateMap(Functions(target), signatures), "target");
    }

    private static uint[] Leaf(uint value) =>
        [0x38600000 + value, 0x38800002, 0x38A00003, 0x38C00004, 0x38E00005, 0x4E800020];

    // reads and writes two registers of one device. the second build uses another base register
    private static readonly uint[] Driver = [0x3C60CD00, 0x80036814, 0x90036800, 0x4E800020];
    private static readonly uint[] DriverRebuilt = [0x3C80CD00, 0x38000001, 0x80046814, 0x90046800, 0x4E800020];

    [Fact]
    public void RegistersIdentifyADriverThatWasCompiledDifferently()
    {
        uint[][] target = [Leaf(1), DriverRebuilt];
        var result = MatchFunctions([Driver, Leaf(9)], ["driver", "other"], target);
        Assert.Equal("driver", result.NameOf(AddressOf(target, 1)));

        // the same registers in two functions prove nothing
        result = MatchFunctions([Driver, Leaf(9)], ["driver", "other"], [DriverRebuilt, [0x38000001, .. DriverRebuilt]]);
        Assert.Empty(result.AddressesOf("driver"));
        result = MatchFunctions([Driver, [0x38000001, .. Driver]], ["driver", "other"], target);
        Assert.Empty(result.AddressesOf("driver"));

        // a write where the driver reads
        result = MatchFunctions([Driver, Leaf(9)], ["driver", "other"], [[0x3C80CD00, 0x38000001, 0x90046814, 0x90046800, 0x4E800020]]);
        Assert.Empty(result.AddressesOf("driver"));
    }

    [Fact]
    public void CallsInTheSameOrderIdentifyACallerAndItsCallees()
    {
        string[] names = ["caller", "a", "b", "c", "d", "e"];
        uint[] caller = [1, 2, 3, 4, 5, 0x4E800020];
        uint[] rebuilt = [0x38000001, 1, 2, 3, 0x38000001, 4, 5, 0x4E800020];
        uint[] changed = [0x38000001, .. Leaf(5)];
        uint[][] source = [caller, Leaf(1), Leaf(2), Leaf(3), Leaf(4), Leaf(5)];

        uint[][] target = [rebuilt, Leaf(1), Leaf(2), Leaf(3), Leaf(4), changed];
        var result = MatchFunctions(source, names, target);
        Assert.Equal("caller", result.NameOf(AddressOf(target, 0)));
        Assert.Equal("e", result.NameOf(AddressOf(target, 5)));

        uint[][] reordered = [[0x38000001, 2, 1, 3, 4, 5, 0x4E800020], .. target[1..]];
        Assert.Empty(MatchFunctions(source, names, reordered).AddressesOf("caller"));
        uint[][] twice = [.. target, rebuilt];
        Assert.Empty(MatchFunctions(source, names, twice).AddressesOf("caller"));
        // three known callees are too few
        uint[][] unknown = [rebuilt, Leaf(1), Leaf(2), Leaf(3), [0x38000001, .. Leaf(4)], changed];
        Assert.Empty(MatchFunctions(source, names, unknown).AddressesOf("caller"));
    }

    private static DolFile Image(uint high, uint low, uint call) =>
        SyntheticDolFactory.Create(0x80004000, 0x80000000 + (high << 16), 0x100,
            SyntheticDolFactory.Text(0, 0x80004000,
                0x3C208001, 0x3C408000 + high, 0x3DA08000 + high, 0x4E800020,
                0x3C608000 + high, 0x38830000 + low, 0x60650004 + low, 0x80C30008 + low,
                0x80ED000C + low, 0x81020010 + low, 0x60000000, call, 0x4E800020,
                0x806D0000 + low, 0x4E800020, 0x806D0000 + low, 0x4E800020,
                0x9421FFF0, 0x4E800020, 0),
            SyntheticDolFactory.Data(2, 0x80005000, 0x80, 0, 0x40, 0x3c, 0, 0, 0, 0));
}
