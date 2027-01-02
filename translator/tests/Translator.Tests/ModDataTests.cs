using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Parsing.Kamek;
using Translator.Core.Parsing.Rel;

namespace Translator.Tests;

public sealed class ModDataTests
{
    private const uint ModuleBase = 0x81200000;
    private const uint LinkBase = 0x803992E0;

    /// <summary>runtime/tests/game_data_tests.cpp reads the same file.</summary>
    [Fact]
    public void LayoutIsTheOneTheRuntimeReads()
    {
        var data = new ModData
        {
            Name = "Test pack",
            Product = ModProduct.RetroRewind,
            AfterModules = true
        };
        data.Writes.Add(new ModWrite("code", 0x80001800, new byte[] { 0x4B, 2, 3, 5, 5, 6, 7, 8 }));
        data.Zeros.Add(new ModZero(0x80001806, 2));
        data.Patches.Add(new ModPatch(0x80001800, 4, 0x48000010, 0x03FFFFFC));
        data.Patches.Add(new ModPatch(0x80001804, 2, 0xFFFFABCD));
        data.Patches.Add(new ModPatch(0x80001804, 1, 0x11, Expected: 0xAB));
        data.Patches.Add(new ModPatch(0x80001805, 1, 0x22, Expected: 0xFF));
        data.ExecutableRanges.Add(new ModRange(0x80001800, 0x80001808, "code"));
        data.Reservations.Add(new ModRange(0x80001800, 0x80002000, "pack \u00E9"));
        data.Constructors.Add(new ModZero(0x80001808, 8));
        data.InitCalls.Add(new ModInitCall(0x80003000, 5, 1, "pack start"));
        data.Originals.Add(new ModOriginal(
            0x80510000, SyntheticRelFactory.CreateBytes(3, [0x4E800020], [7], bssSize: 0x20)));

        Assert.Equal(GameDataFileTests.Fixture(ModData.FileName), data.Build());
    }

    [Fact]
    public void RejectsPatchesOfOtherWidths()
    {
        var data = new ModData { Name = "pack" };
        data.Patches.Add(new ModPatch(0x80001800, 3, 0));
        Assert.Contains("0x80001800", Assert.Throws<InvalidDataException>(data.Build).Message);
    }

    [Fact]
    public void ModulesBringTheirBranchIslandAndOriginalBytes()
    {
        const uint target = 0x80004000;
        var images = RelLinker.Link(
        [
            (SyntheticRelFactory.Load(1, [0x48000001, 0x4E800020], [0], bssSize: 0x604000 - 0xA0, relocations:
                [new(0, RelocationType.R_PPC_REL24, SyntheticRelFactory.Code, 0, 0, target)]), null),
            (SyntheticRelFactory.Load(2, [0x48000001], [0], relocations:
                [new(0, RelocationType.R_PPC_REL24, SyntheticRelFactory.Code, 0, 0, target)]), null)
        ]);
        var island = Assert.Single(images, image => image.BranchIsland.Length != 0);
        var data = new ModData { Name = "pack" };
        data.AddGame(
            SyntheticDolFactory.Create(target, sections:
            [
                SyntheticDolFactory.Text(0, target, 0, 0x4E800020, 0x4E800020),
                SyntheticDolFactory.Text(1, 0x80006000, 0x4E800020)
            ]),
            images, [target + 4, target + 8]);

        // the second section has no translated function, and modules are guarded when they load
        Assert.Equal(
        [
            new ModRange(target + 4, target + 12, "main.dol:.init"),
            new ModRange(island.IslandRange.Start, island.IslandRange.End, "branch island")
        ], data.ExecutableRanges);
        Assert.Equal(images.Select(image => image.BaseAddress), data.Originals.Select(original => original.Home));
        // not relocated
        Assert.Equal(0x48000001u, BinaryPrimitives.ReadUInt32BigEndian(
            data.Originals[1].Data.Span[(int)SyntheticRelFactory.CodeOffset..]));
    }

    [Fact]
    public void KamekModuleIsPlacedAndStarted()
    {
        var image = Enumerable.Range(0, 0x30).Select(i => (byte)i).ToArray();
        var hash = new byte[20];
        var initCall = new ModInitCall(ModuleBase + 0x20, ModuleBase, 1, "helper");
        var module = new KamekModule(LinkBase, image, hash, 0x10, 0x40,
            new AddressRange(ModuleBase + 8, ModuleBase + 0x10), KamekModData.Join([ModuleBase + 4, ModuleBase, ModuleBase + 0x20]));
        var manifest = Manifest(executable: true, flags: ["Executable"]);
        ModData Build(bool runCode)
        {
            var data = new ModData { Name = "pack", AfterModules = true };
            KamekModData.Add(data, module, Plan(manifest), manifest, [], [], initCall, runCode);
            return data;
        }

        var complete = Build(runCode: true);
        Assert.Equal([ModuleBase, 0x800017B0u], complete.Writes.Select(write => write.Address));
        Assert.Equal([new ModZero(ModuleBase + 0x10, 0x40)], complete.Zeros);
        Assert.Equal([new ModRange(ModuleBase, ModuleBase + 0x50, "Kamek module")], complete.Reservations);
        Assert.Equal(
        [
            new ModRange(0x80001000, 0x80001010, "main.dol:.text"),
            new ModRange(ModuleBase, ModuleBase + 8, "Kamek module"),
            new ModRange(ModuleBase + 0x20, ModuleBase + 0x24, "Kamek module")
        ], complete.ExecutableRanges);
        Assert.Equal([new ModZero(ModuleBase + 8, 8)], complete.Constructors);
        Assert.Equal([initCall], complete.InitCalls);

        var failed = Build(runCode: false);
        Assert.Empty(failed.Constructors);
        Assert.Empty(failed.InitCalls);
    }

    [Fact]
    public void CodeIsGuardedFromItsFirstTranslatedFunction()
    {
        var manifest = new BaseManifest("test", 1, "RMCP01", "P", "hash", 0x80510000,
            [
                new BaseSectionMetadata(".init", "main.dol", 0x80001000, 0x80001010, true, false, null, 0),
                new BaseSectionMetadata("menu.rel:1", "menu.rel", 0x80510080, 0x80510090, true, false, null, 0)
            ],
            [
                new BaseFunctionRangeMetadata(0x80001000, 0x80001004, "data", ".init", 0, "test", ["Executable"]),
                new BaseFunctionRangeMetadata(0x80001008, 0x80001010, "b", ".init", 0, "test", ["HasKnownTranslation"]),
                new BaseFunctionRangeMetadata(0x80001004, 0x80001008, "a", ".init", 0, "test", ["HasKnownTranslation"])
            ], "ranges.json");
        var data = new ModData { Name = "pack" };
        KamekModData.Add(data, Module(), Plan(manifest), manifest, [], [], null, true);

        Assert.Equal([new ModRange(0x80001004, 0x80001010, "main.dol:.init")], data.ExecutableRanges);
    }

    /// <summary>Patches to code resolve against the module's link address and are applied in file order.</summary>
    [Fact]
    public void OverlappingCodePatchesEndUpLikeTheTranslatedOverlay()
    {
        var root = Directory.CreateTempSubdirectory("mod-data-order-");
        try
        {
            var original = Enumerable.Range(0, 0x10).Select(i => (byte)i).ToArray();
            File.WriteAllBytes(Path.Combine(root.FullName, "base_text.bin"), original);
            var manifest = Manifest(executable: true, flags: ["Executable"]);
            var chunk = Chunk(
                // the later write covers the earlier one
                Command(KamekCommandId.Write16, 0x80001006, 0x7530),
                Command(KamekCommandId.Write32, 0x80001004, 0x7C601B78));
            var plan = KamekPatchPlanner.Build(chunk, manifest, ModuleBase);
            var overlays = OverlayFunctionBuilder.BuildAndWrite(chunk, manifest, plan, root.FullName, root.FullName);
            var overlay = File.ReadAllBytes(Path.Combine(
                root.FullName, "overlay_images", Assert.Single(overlays.OverlayFunctions).ImageFile));

            var guest = original.ToArray();
            foreach (var patch in Patches(manifest, plan)) Apply(guest, patch);
            Assert.Equal(overlay, guest);
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Fact]
    public void CodePatchesAreEncodedForTheLinkAddress()
    {
        var manifest = Manifest(executable: true, flags: ["Executable"]);
        var patches = Patches(manifest, Plan(manifest,
            Command(KamekCommandId.Addr32, 0x80001000, 0x10),
            Command(KamekCommandId.Addr16Lo, 0x80001002, 0x9000),
            Command(KamekCommandId.Addr16Hi, 0x80001002, 0x9000),
            Command(KamekCommandId.Addr16Ha, 0x80001002, 0x9000),
            Command(KamekCommandId.Rel24, 0x80001004, 0x20),
            Command(KamekCommandId.Branch, 0x80001008, 0x20),
            Command(KamekCommandId.BranchLink, 0x8000100C, 0x80001000),
            Command(KamekCommandId.CondWritePointer, 0x80001000, 0x10, 5)));

        Assert.Equal(
        [
            new ModPatch(0x80001000, 4, LinkBase + 0x10),
            new ModPatch(0x80001002, 2, 0x22E0),
            new ModPatch(0x80001002, 2, 0x803A),
            new ModPatch(0x80001002, 2, 0x803A),
            new ModPatch(0x80001004, 4, LinkBase + 0x20 - 0x80001004, 0x03FFFFFC),
            new ModPatch(0x80001008, 4, 0x48000000 | (LinkBase + 0x20 - 0x80001008)),
            new ModPatch(0x8000100C, 4, 0x4BFFFFF5),
            new ModPatch(0x80001000, 4, LinkBase + 0x10, Expected: 5)
        ], patches);
    }

    [Fact]
    public void BranchesThatCannotReachTheirTargetAreRejected()
    {
        var manifest = Manifest(executable: true, flags: ["Executable"]);
        var plan = Plan(manifest, Command(KamekCommandId.Branch, 0x80001000, 0x90000000));
        Assert.Contains("0x90000000", Assert.Throws<InvalidDataException>(() => Patches(manifest, plan)).Message);
    }

    [Fact]
    public void DataPatchesKeepTheirOrderAndUseTheRealAddress()
    {
        var manifest = Manifest(executable: false, flags: []);
        var patches = Patches(manifest, Plan(manifest,
            Command(KamekCommandId.Write16, 0x80001006, 0x7530),
            Command(KamekCommandId.Write32, 0x80001004, 0x7C601B78),
            Command(KamekCommandId.Write8, 0x80001005, 0x11),
            Command(KamekCommandId.CondWrite32, 0x80001004, 0x12345678, 0x7C111B78),
            Command(KamekCommandId.Addr32, 0x80001004, 0x10)));

        Assert.Equal(
        [
            new ModPatch(0x80001006, 2, 0x7530),
            new ModPatch(0x80001004, 4, 0x7C601B78),
            new ModPatch(0x80001005, 1, 0x11),
            new ModPatch(0x80001004, 4, 0x12345678, Expected: 0x7C111B78),
            new ModPatch(0x80001004, 4, ModuleBase + 0x10)
        ], patches);
    }

    private static KamekModule Module() => new(LinkBase, new byte[0x10], null, 0x10, 0, default, []);

    private static List<ModPatch> Patches(BaseManifest manifest, KamekPatchPlan plan)
    {
        var data = new ModData { Name = "pack" };
        KamekModData.Add(data, Module(), plan, manifest, [], [], null, true);
        return data.Patches;
    }

    private static KamekPatchPlan Plan(BaseManifest manifest, params KamekCommand[] commands) =>
        KamekPatchPlanner.Build(Chunk(commands), manifest, ModuleBase);

    private static KamekChunk Chunk(params KamekCommand[] commands) =>
        new(0, 0, 0, 0x10, 0, 0, 0x30, new byte[0x10], commands);

    private static KamekCommand Command(KamekCommandId id, uint address, params uint[] arguments) =>
        new(0, 0, id, true, address, arguments);

    private static BaseManifest Manifest(bool executable, string[] flags) => new("test", 1, "RMCP01", "P", "hash", 0,
        [new BaseSectionMetadata(executable ? ".text" : ".data", "main.dol", 0x80001000, 0x80001010, executable, false,
            executable ? "base_text.bin" : null, 0)],
        executable ? [new BaseFunctionRangeMetadata(0x80001000, 0x80001010, "func", ".text", 0, "test", flags)] : [],
        "ranges.json");

    // what mod_data.cpp does with a patch
    private static void Apply(byte[] guest, ModPatch patch)
    {
        var target = guest.AsSpan((int)(patch.Address - 0x80001000), patch.Width);
        uint current = 0;
        foreach (var value in target) current = current << 8 | value;
        if (patch.Expected is { } expected && current != expected) return;
        current = current & ~patch.Mask | patch.Value & patch.Mask;
        for (var i = patch.Width - 1; i >= 0; i--, current >>= 8) target[i] = (byte)current;
    }
}
