using System.Text.Json;
using System.Text.RegularExpressions;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Build;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Parsing.Kamek;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// A small game and a Kamek module that patches it, translated by the real translate-mod command, so the
/// corpus has both profiles with everything that differs between them.
/// </summary>
internal static class FastgenModCorpus
{
    private const uint Return = 0x4E800020;
    private const uint Nop = 0x60000000;
    private const uint WriteF31 = 0xFFE00890; // fmr f31,f1

    private const uint Replaced = 0x80200000;
    private const uint StartsToWriteFloat = 0x80200040;
    private const uint Caller = 0x80200080;
    private const uint StopsWritingFloat = 0x802000C0;
    private const uint SkipCaller = 0x80200100;
    private const uint HookCaller = 0x80200140;
    private const uint Jump = 0x80200180;
    private const uint Cache = 0x802001C0;
    private const uint PatchedCache = 0x80200200;
    private const uint ReplacedCallback = 0x80200240;
    private const uint CallbackCaller = 0x80200280;
    private const uint RawCaller = 0x802002C0;
    private const uint Raw = RawCaller + 32; // only the runtime has this one, like PPCMfhid2
    private const uint Shared = 0x80200300;
    private const uint EscapeCaller = 0x80200340;
    // their callers are in the coverage corpus
    internal const uint GuardedInitializer = 0x80200380;
    internal const uint Increment = 0x802003C0;

    // where each hook goes on: one skips its return, the others jump back by themselves
    private const uint SkipResume = SkipCaller + 36;
    private const uint JumpResume = Jump + 8;
    private const uint EscapeResume = EscapeCaller + 20;

    private const uint Boot = 0x80003000;
    private const uint Rel = 0x80008000;
    private const uint Data = 0x802F0000;
    private const uint Module = MemoryLayout.RamBase + MemoryLayout.RamSize;
    private const uint ModuleLinkBase = 0x80900160;

    // offsets in the module
    private const uint Override = 0x000;
    private const uint SkipHook = 0x040;
    private const uint PlainHook = 0x080;
    private const uint ModuleCache = 0x0C0;
    private const uint Constructor = 0x100;
    private const uint CallbackOverride = 0x120;
    private const uint PointerCall = 0x140;
    private const uint Constructors = 0x180;
    private const uint Pointer = 0x188;
    private const uint Counter = 0x18C;
    // a hook that jumps back counts as one that never returns, and so does what ends right before it
    private const uint JumpHook = 0x200;
    private const uint EscapeHook = 0x300;
    private const uint ModuleSize = 0x308;

    private static readonly uint[] Overlays =
    [
        Replaced, StartsToWriteFloat, StopsWritingFloat, SkipCaller, HookCaller, Jump, PatchedCache, ReplacedCallback,
        EscapeCaller, GuardedInitializer, Increment
    ];

    private static uint Branch(uint from, uint to, bool link = true) =>
        (link ? 0x48000001u : 0x48000000u) | (unchecked(to - from) & 0x03FFFFFC);

    // stwu r1,-16(r1); mflr r0; stw r0,20(r1); body; lwz r0,20(r1); mtlr r0; addi r1,r1,16; blr
    private static uint[] Framed(params uint[] body) =>
        [0x9421FFF0, 0x7C0802A6, 0x90010014, .. body, 0x80010014, 0x7C0803A6, 0x38210010, Return];

    public static IEnumerable<(uint Address, uint[] Words, TranslationOptions Options)> Programs()
    {
        // what a base translation knows about the patches of its mod
        var options = new TranslationOptions(EnableLeafInlining: false, ModOverridableCallTargets: Overlays.ToHashSet());
        yield return (Replaced, [0x38630001, Return], options);
        yield return (StartsToWriteFloat, [Nop, 0x38630001, Return], options);
        yield return (Caller, Framed(Branch(Caller + 12, Replaced), Branch(Caller + 16, StartsToWriteFloat),
            Branch(Caller + 20, StopsWritingFloat)), options);
        yield return (StopsWritingFloat, [WriteF31, 0x38630001, Return], options);
        // the hook replaces the nop and returns to the last addi
        yield return (SkipCaller, Framed(Nop, 0x38630001, 0x38630001, 0x38630001, 0x38630001, 0x38630001, 0x38630002), options);
        yield return (HookCaller, Framed(Nop, 0x38630001), options);
        yield return (Jump, [0x38630001, Nop, 0x38630002, Return], options);
        // dcbst 0,r3; li r0,2; mtctr r0; loop: dcbf r3,r4; sync; icbi 0,r3; icbi r3,r4; isync; dcbi r3,r4; addi r4,r4,32; bdnz loop
        yield return (Cache, [0x7C00186C, 0x38000002, 0x7C0903A6, 0x7C0320AC, 0x7C0004AC, 0x7C001FAC, 0x7C0327AC, 0x4C00012C,
            0x7C0323AC, 0x38840020, 0x4200FFE4, Return], options);
        yield return (PatchedCache, [0x38630001, 0x7C00186C, 0x7C0327AC, 0x4C00012C, Return], options);
        yield return (ReplacedCallback, [0x38630001, Return], options);
        yield return (CallbackCaller, Framed(Branch(CallbackCaller + 12, ReplacedCallback)), options);
        yield return (RawCaller, [.. Framed(Branch(RawCaller + 12, Raw)), Nop, Return],
            options with { KnownFunctionEntryPoints = new HashSet<uint> { Raw } });
        yield return (Shared, [0x38630003, Return], options);
        yield return (EscapeCaller, Framed(Nop, 0x38630001, 0x38630002), options);
        yield return (GuardedInitializer, FastgenCallCorpus.GuardedWords, options);
        yield return (Increment, [0x38630001, Return], options);
    }

    private static uint[] ModuleWords()
    {
        var words = new uint[ModuleSize / 4];
        void Write(uint offset, params uint[] code) => code.CopyTo(words, offset / 4);

        // the first call gets its target from a command
        Write(Override, Framed(0x48000001, Branch(Override + 16, ModuleCache), 0x38630010));
        // mflr r12; addi r12,r12,20; mtlr r12; blr
        Write(SkipHook, 0x7D8802A6, 0x398C0014, 0x7D8803A6, Return);
        Write(PlainHook, 0x38630001, Return);
        Write(JumpHook, 0x38630005, 0x48000000);
        Write(EscapeHook, 0x38630005, 0x48000000);
        Write(ModuleCache, 0x7C00186C, 0x7C0320AC, 0x7C0004AC, 0x7C001FAC, 0x7C0327AC, 0x4C00012C, Return);
        // lis r4,Counter@ha; addi r4,r4,Counter@l; li r0,1; stw r0,0(r4); blr
        Write(Constructor, 0x3C800000, 0x38840000, 0x38000001, 0x90040000, Return);
        Write(CallbackOverride, 0x38630009, Return);
        // lis r12,Pointer@ha; lwz r12,Pointer@l(r12); mtctr r12; bctr
        Write(PointerCall, 0x3D800000, 0x818C0000, 0x7D8903A6, 0x4E800420);
        return words;
    }

    private static uint[] Commands()
    {
        static uint[] Command(KamekCommandId id, uint address, params uint[] arguments) =>
            address >= MemoryLayout.RamBase
                ? [(uint)id << 24 | 0x00FFFFFE, address, .. arguments]
                : [(uint)id << 24 | address, .. arguments];
        return
        [
            .. Command(KamekCommandId.Branch, Replaced, Override),
            .. Command(KamekCommandId.Write32, StartsToWriteFloat, WriteF31),
            .. Command(KamekCommandId.CondWrite32, StopsWritingFloat, Nop, WriteF31),
            .. Command(KamekCommandId.BranchLink, SkipCaller + 12, SkipHook),
            .. Command(KamekCommandId.BranchLink, HookCaller + 12, PlainHook),
            .. Command(KamekCommandId.Branch, Jump + 4, JumpHook),
            .. Command(KamekCommandId.BranchLink, EscapeCaller + 12, EscapeHook),
            .. Command(KamekCommandId.Write16, PatchedCache + 2, 7),
            // the lis of the returned address, so the stack and the guard byte stay as they are
            .. Command(KamekCommandId.Write32, GuardedInitializer + 36, WriteF31),
            .. Command(KamekCommandId.Write32, Increment, WriteF31),
            .. Command(KamekCommandId.Branch, ReplacedCallback, CallbackOverride),
            .. Command(KamekCommandId.Addr32, Data + 4, PointerCall),
            .. Command(KamekCommandId.Write32, Data + 8, 0x12345678),
            .. Command(KamekCommandId.Rel24, Override + 12, Shared),
            .. Command(KamekCommandId.Rel24, JumpHook + 4, JumpResume),
            .. Command(KamekCommandId.Rel24, EscapeHook + 4, EscapeResume),
            .. Command(KamekCommandId.Addr16Ha, Constructor + 2, Counter),
            .. Command(KamekCommandId.Addr16Lo, Constructor + 6, Counter),
            .. Command(KamekCommandId.Addr16Ha, PointerCall + 2, Pointer),
            .. Command(KamekCommandId.Addr16Lo, PointerCall + 6, Pointer),
            .. Command(KamekCommandId.Addr32, Constructors, Constructor),
            .. Command(KamekCommandId.Addr32, Constructors + 4, PointerCall),
            .. Command(KamekCommandId.Addr32, Pointer, ModuleCache)
        ];
    }

    /// <summary>Translates the mod against the base that was just written and adds both to the shards.</summary>
    public static TranslatedBuildShardOptions Configure(TranslatedBuildShardOptions options, string generated)
    {
        var root = Path.Combine(generated, "mod");
        var assets = Directory.CreateDirectory(Path.Combine(root, "Assets")).FullName;
        var output = Path.Combine(root, "output");

        // the only native here is the real one that replaces a translated function
        const string native = "hle/os/os_init.cpp";
        var natives = Path.Combine(root, "runtime", "src");
        Directory.CreateDirectory(Path.GetDirectoryName(Path.Combine(natives, native))!);
        File.Copy(Path.Combine(options.NativeSourceDirectory, native), Path.Combine(natives, native));
        string[] map = [$"{Raw:X8} PPCMfhid2"];
        var raw = RuntimeNativeIndexBuilder.Build(natives).Bind(FunctionMap.Parse(map, "synthetic")).Registrations;
        Assert.True(Assert.Single(raw).IsTranslatedOverride);

        var programs = Programs().ToArray();
        var text = new uint[(programs.Max(p => p.Address + (uint)p.Words.Length * 4) - Replaced) / 4];
        foreach (var (address, words, _) in programs) words.CopyTo(text, (address - Replaced) / 4);
        var dol = Path.Combine(assets, "main.dol");
        File.WriteAllBytes(dol, SyntheticDolFactory.CreateBytes(Boot, sections:
        [
            SyntheticDolFactory.Text(0, Boot, 0x3C208001, 0x3C408000, 0x3DA08000, Return),
            SyntheticDolFactory.Text(1, Replaced, text),
            // the game also calls the callback through this pointer
            SyntheticDolFactory.Data(0, Data, PackFixture.Words(ReplacedCallback, 0, 0, 0))
        ]));
        var rel = Path.Combine(assets, "empty.rel");
        File.WriteAllBytes(rel, new byte[0x48]);
        File.WriteAllLines(Path.Combine(root, "MAP.txt"), map);
        var project = Path.Combine(root, "recomp.yml");
        File.WriteAllText(project, $"""
            game_id: TESP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(dol)}
            rels:
              - path: empty.rel
                sha256: {ChecksumUtilities.Sha256HexOfFile(rel)}
                address: 0x{Rel:X8}
            """);

        var manifest = Path.Combine(root, "base.json");
        File.WriteAllBytes(Path.Combine(root, "base.bin"), PackFixture.Words(text));
        File.WriteAllText(manifest, JsonSerializer.Serialize(new BaseManifest("synthetic", 1, "TESP01", "P", "", Rel,
            [
                new BaseSectionMetadata(".text", "main.dol", Replaced, Replaced + (uint)text.Length * 4, true, false, "base.bin", 0),
                new BaseSectionMetadata(".data", "main.dol", Data, Data + 16, false, true, null, 0)
            ],
            [.. programs.Select(p => new BaseFunctionRangeMetadata(p.Address, p.Address + (uint)p.Words.Length * 4,
                $"func_{p.Address:X8}", ".text", p.Address - Replaced, "synthetic", ["Executable"]))],
            "ranges.json")));

        var code = PackFixture.Words(ModuleWords());
        var commands = PackFixture.Words(Commands());
        var pul = Path.Combine(root, "Code.pul");
        File.WriteAllBytes(pul,
        [
            .. PackFixture.Words(KamekChunk.Magic0, KamekChunk.Magic1, 0x20, ModuleSize, Constructors, Pointer,
                (uint)(KamekChunk.HeaderSize + code.Length + commands.Length), 0),
            .. code, .. commands
        ]);

        // translate-mod refuses a base that wasn't made for this module
        var metadata = Path.Combine(root, "base_translation_output.json");
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadata,
            BaseTranslationOutputMetadataFile.Read(options.BaseMetadataPath) with
            {
                ModPatchAwareness = [new BaseTranslationModPatchAwareness("mod", ChecksumUtilities.Sha256HexOfFile(pul))]
            });

        var thunks = GuestSaveRestoreThunks.Current;
        var jumps = GuestJumps.Current;
        try
        {
            string[] arguments =
            [
                "translate-mod", "--project", project, "--code-pul", pul, "--base-manifest", manifest,
                "--base-translation-output-metadata", metadata, "--out", output, "--mod-name", "Corpus", "--region", "P",
                "--module-guest-base", $"0x{Module:X8}", "--module-link-base", $"0x{ModuleLinkBase:X8}",
                "--skip-retro-wfc", "--emit-cpp", "--threads", "1"
            ];
            // in this process, so the coverage sees what it writes
            var main = typeof(TranslationProjectConfig).Assembly.EntryPoint!;
            Assert.Equal(0, Assert.IsType<int>(main.Invoke(null, [arguments])));
        }
        finally
        {
            GuestSaveRestoreThunks.Current = thunks;
            GuestJumps.Current = jumps;
        }

        var index = options.NativeIndex!;
        return options with
        {
            RetroResolvedProfilePath = Path.Combine(output, "resolved_dispatch_profile.json"),
            RetroCppDirectory = Path.Combine(output, "cpp"),
            NativeIndex = index with { Registrations = [.. index.Registrations, .. raw] }
        };
    }

    public static void Verify(string generated)
    {
        var shards = Path.Combine(generated, "build_shards");
        var rows = File.ReadAllLines(Path.Combine(shards, "fastgen.tsv")).Skip(1).Select(row => row.Split('\t')).ToArray();
        var functions = rows.Where(row => row[1] == "function").ToArray();
        string Read(string path) => File.ReadAllText(Path.Combine(shards, path)).ReplaceLineEndings("\n");

        // the shard of one function, without its neighbours
        string Source(string scope, string symbol)
        {
            var path = Assert.Single(functions, row => row[0] == scope && row[3] == symbol)[2];
            var source = Read(path);
            var start = source.IndexOf($"#line 1 \"{symbol}.cpp\"\n", StringComparison.Ordinal);
            Assert.True(start >= 0, $"{symbol} is not in {path}");
            var end = source.IndexOf("#line 1 \"", start + 1, StringComparison.Ordinal);
            return end < 0 ? source[start..] : source[start..end];
        }
        static string Call(uint target, string winner) =>
            $"MKW_STATIC_TRANSLATED_CALL(0x{target:X8}u, MKW_TRANSLATED_BODY({winner}), ctx)";
        static string Guarded(uint target, string winner) =>
            $"MKW_STATIC_TRANSLATED_GUARDED_CALL(0x{target:X8}u, MKW_TRANSLATED_BODY({winner}), ctx, 0x80000000u)";
        static string Base(uint address) => $"func_{address:X8}";
        static string Overlay(uint address) => $"rr_overlay_{address:X8}";

        foreach (var shard in functions.Where(row => row[0] == "mod").GroupBy(row => row[2]))
            Assert.Equal(Regex.Matches(Read(shard.Key), @"(?m)^MKW_TRANSLATED_ENTRY\((\w+)\)").Select(m => m.Groups[1].Value),
                shard.Select(row => row[3]));

        // callers of a function that the mod changes exist once per profile
        foreach (var caller in new[] { Caller, CallbackCaller })
        {
            Assert.StartsWith("base_portable_sensitive/", Assert.Single(functions, row => row[0] == "base" && row[3] == Base(caller))[2]);
            Assert.StartsWith("retro_portable_sensitive/", Assert.Single(functions, row => row[0] == "mod" && row[3] == Base(caller))[2]);
            Assert.DoesNotContain(functions, row => row[0] == "shared" && row[3] == Base(caller));
        }
        foreach (var address in new[] { Cache, RawCaller, Shared })
            Assert.Single(functions, row => row[0] == "shared" && row[3] == Base(address));

        var vanilla = Source("base", Base(Caller));
        Assert.Contains(Call(Replaced, Base(Replaced)), vanilla);
        Assert.Contains(Call(StartsToWriteFloat, Base(StartsToWriteFloat)), vanilla);
        Assert.Contains(Guarded(StopsWritingFloat, Base(StopsWritingFloat)), vanilla);
        var modded = Source("mod", Base(Caller));
        Assert.Contains(Call(Replaced, Overlay(Replaced)), modded);
        Assert.Contains(Guarded(StartsToWriteFloat, Overlay(StartsToWriteFloat)), modded);
        Assert.Contains(Call(StopsWritingFloat, Overlay(StopsWritingFloat)), modded);
        // the mod profile keeps a function dynamic when the game's data points at it
        Assert.Contains(Call(ReplacedCallback, Base(ReplacedCallback)), Source("base", Base(CallbackCaller)));
        Assert.Contains($"InvokeDirectCpu<0x{ReplacedCallback:X8}u>(ctx)", Source("mod", Base(CallbackCaller)));

        string[] mod =
        [
            .. Overlays.Select(Overlay),
            .. new[] { SkipResume, JumpResume, EscapeResume }.Select(address => $"rr_continue_{address:X8}"),
            .. new[]
            {
                Override, SkipHook, PlainHook, ModuleCache, Constructor, CallbackOverride, PointerCall, JumpHook, EscapeHook
            }.Select(offset => $"rr_kamek_{Module + offset:X8}")
        ];
        foreach (var symbol in mod)
            Assert.StartsWith("retro_mod/", Assert.Single(functions, row => row[0] == "mod" && row[3] == symbol)[2]);

        var skip = Source("mod", Overlay(SkipCaller));
        Assert.Contains("switch (ctx->lr & ~3u)", skip);
        Assert.Contains($"case 0x{SkipResume:X8}u:", skip);

        // code with a mod checks the lines it flushes, in the game as well as in the module
        Assert.Contains("PpcValidateCacheLine(", Source("shared", Base(Cache)));
        Assert.Contains("PpcValidateCacheLine(", Source("mod", Overlay(PatchedCache)));
        Assert.Contains("PpcValidateCacheLine(", Source("mod", $"rr_kamek_{Module + ModuleCache:X8}"));

        // both profiles reach the native that replaces a translated function directly and through their table
        Assert.Contains($"InvokeDirectCpu<0x{Raw:X8}u>(ctx)", Source("shared", Base(RawCaller)));
        Assert.Contains(Directory.EnumerateFiles(Path.Combine(shards, "base_common"), "*_traits.h"),
            path => File.ReadAllText(path).Contains($"MKW_TRANSLATED_TRAIT({Raw:X8}, PPCMfhid2_HLE, 0xFFFFFFFFu);", StringComparison.Ordinal));
        foreach (var (scope, guarded) in new[]
        {
            ("base", Base(StopsWritingFloat)), ("mod", Overlay(StartsToWriteFloat)),
            ("mod", Overlay(GuardedInitializer)), ("mod", Overlay(Increment))
        })
        {
            var table = Read(Assert.Single(rows, row => row[0] == scope && row[1] == "dispatch")[2]);
            Assert.Contains($"{{0x{Raw:X8}u, &PPCMfhid2_HLE, 0xFFFFC000u, false}}", table);
            Assert.Matches($@"MKW_GUARDED_INDIRECT_RECORD\(0x\w+u, {guarded}, 0x80000000u\)", table);
        }
        Assert.NotEmpty(File.ReadAllBytes(Path.Combine(shards, ModData.FileName)));
    }
}
