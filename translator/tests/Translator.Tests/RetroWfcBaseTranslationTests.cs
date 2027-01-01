using System.Text.RegularExpressions;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Parsing.Kamek;

namespace Translator.Tests;

/// <summary>
/// The base translation has to respect the Retro WFC payload's patches like the Code.pul's: a patched
/// leaf stays a call, and a base made for other patches is not reused.
/// </summary>
public sealed class RetroWfcBaseTranslationTests : IDisposable
{
    private const uint Caller = 0x80004000;
    private const uint Leaf = 0x80004020;
    private const uint Entry = 0x80004100;

    private readonly string _root = Path.Combine(Path.GetTempPath(), $"translator-wfc-base-{Guid.NewGuid():N}");

    public RetroWfcBaseTranslationTests()
    {
        Directory.CreateDirectory(PathOf("Assets"));
        Directory.CreateDirectory(PathOf("mod/Binaries"));
        File.WriteAllBytes(PathOf("Assets/main.dol"), SyntheticDolFactory.CreateBytes(Entry,
            sections:
            [
                SyntheticDolFactory.Text(0, Caller,
                    0x38630004u, // addi r3,r3,4
                    0x4800001Du, // bl Leaf
                    0x38630001u, // addi r3,r3,1
                    0x4E800020u),
                SyntheticDolFactory.Text(1, Leaf,
                    0x38630001u, // addi r3,r3,1
                    0x38630001u, // addi r3,r3,1
                    0x4E800020u),
                SyntheticDolFactory.Text(2, Entry,
                    0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                    0x4E800020u)
            ]));
        // The Code.pul itself touches neither function.
        WriteCodePul("mod/Binaries/Code.pul", 0x80001920);
        File.WriteAllLines(PathOf("MAP.txt"), [$"{Caller:X8} caller", .. GuestSaveRestoreThunkTestDefaults.MapLines]);
        File.WriteAllText(PathOf("recomp.yml"), $"""
            game_id: RMCP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(PathOf("Assets/main.dol"))}
            profiles:
              retro-rewind:
                mod_root: mod
                retro_wfc: true
            """);
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);

    [Theory]
    [InlineData(3, Leaf + 4, 0u)] // call hook inside the leaf
    [InlineData(4, Leaf - 12, 0u)] // ctr hook before the leaf, its last word lands in it
    [InlineData(0, Leaf + 6, 2u)] // halfword write into an instruction
    [InlineData(0, Leaf - 4, 8u)] // byte patch that runs into the leaf
    public void LeavesPatchedByThePayloadAreNotCopied(int type, uint address, uint arg1)
    {
        TranslateBase();
        Assert.DoesNotContain(Leaf, CallerDependencies());

        TranslateBase(WritePayload("payload.bin", (byte)type, address, arg1));
        Assert.Contains(Leaf, CallerDependencies());
    }

    [Fact]
    public void TheBaseIsReusedUntilThePayloadMovesAHook()
    {
        var payload = WritePayload("payload.bin", 3, Leaf + 4);
        var moved = WritePayload("moved.bin", 3, Leaf);
        // Different bytes, same hooks.
        var updated = WritePayload("updated.bin", 3, Leaf + 4, payloadVersion: 0x00020000);

        TranslateBase(payload);
        Assert.Equal(0, CheckBase(payload));
        Assert.Equal(0, CheckBase(updated));
        Assert.Equal(3, CheckBase(moved));
        Assert.Equal(3, CheckBase(null));

        TranslateBase(moved);
        Assert.Equal(0, CheckBase(moved));
    }

    [Fact]
    public void ABaseMadeWithoutThePayloadOnlyFitsBuildsWithoutIt()
    {
        var payload = WritePayload("payload.bin", 3, Leaf + 4);
        TranslateBase();

        Assert.Equal(0, CheckBase(null));
        Assert.Equal(3, CheckBase(payload));

        // Same Code.pul, so only the payload can make translate-mod refuse this base.
        Assert.True(TranslateModTakesBase(null));
        Assert.False(TranslateModTakesBase(payload));

        TranslateBase(payload);
        Assert.True(TranslateModTakesBase(payload));
        Assert.False(TranslateModTakesBase(null));
    }

    [Fact]
    public void ABaseMadeForTwoProfilesTakesTheSamePayloadOnly()
    {
        Directory.CreateDirectory(PathOf("other/Binaries"));
        WriteCodePul("other/Binaries/Code.pul", 0x80001924);
        File.AppendAllText(PathOf("recomp.yml"), "\n  other:\n    mod_root: other\n");
        var payload = WritePayload("payload.bin", 3, Leaf + 4);
        var moved = WritePayload("moved.bin", 3, Leaf);
        TranslateBase(payload);

        var stamp = BaseTranslationOutputMetadataFile.Read(Metadata).ModPatchAwareness!;
        Assert.Null(stamp.Single(static entry => entry.Profile == "other").RetroWfcPayloadSha256);
        Assert.NotNull(stamp.Single(static entry => entry.Profile == "retro-rewind").RetroWfcPayloadSha256);

        Assert.True(TranslateModTakesBase(payload));
        Assert.False(TranslateModTakesBase(moved));
        Assert.False(TranslateModTakesBase(null));
    }

    [Fact]
    public void AStampFromBeforeThePayloadCountedMeansMadeWithoutOne()
    {
        var payload = WritePayload("payload.bin", 3, Leaf + 4);
        TranslateBase(payload);

        var current = File.ReadAllText(Metadata);
        var old = Regex.Replace(current, ",\"retroWfcPayloadSha256\":\"[0-9a-f]+\"", "", RegexOptions.IgnoreCase);
        Assert.NotEqual(current, old);
        File.WriteAllText(Metadata, old);
        // Only the stamp is left to decide.
        File.Delete(PathOf($"generated/{BaseTranslationModAwareness.FileName}"));

        Assert.True(TranslateModTakesBase(null));
        Assert.False(TranslateModTakesBase(payload));
    }

    private string Metadata => PathOf("generated/base_translation_output.json");

    private string PathOf(string name) => Path.Combine(_root, name);

    private string WritePayload(
        string name, byte type, uint address, uint arg1 = 0, uint payloadVersion = 0x00010000)
    {
        var payload = RetroWfcPayloadLoweringTests.BuildSharedPayloadFixture();
        RetroWfcPayloadLoweringTests.SetFirstPatch(payload, type, address, arg1);
        RetroWfcPayloadLoweringTests.WriteU32(payload, 0x144, payloadVersion);
        File.WriteAllBytes(PathOf(name), payload);
        return PathOf(name);
    }

    private void WriteCodePul(string name, uint address) =>
        File.WriteAllBytes(PathOf(name), BaseTranslationModAwarenessTests.BuildChunk(
            [0x60, 0x00, 0x00, 0x00],
            [BaseTranslationModAwarenessTests.Absolute(KamekCommandId.Write32, address)]));

    private void TranslateBase(string? payload = null)
    {
        var run = Run(
        [
            "translate-recursive", $"0x{Caller:X8}", "--project", PathOf("recomp.yml"),
            "--outdir", PathOf("generated/functions"), "--output-metadata", Metadata, "--threads", "1",
            .. PayloadArguments(payload)
        ]);
        Assert.True(run.ExitCode == 0, $"{run.Output}\n{run.Error}");
    }

    private int CheckBase(string? payload) => Run(
    [
        "check-base-mod-awareness", "--project", PathOf("recomp.yml"), "--profile", "retro-rewind",
        "--translation-output-metadata", Metadata, "--code-pul", PathOf("mod/Binaries/Code.pul"),
        .. PayloadArguments(payload)
    ]).ExitCode;

    // There is no base manifest here, so a base it takes still fails, only later.
    private bool TranslateModTakesBase(string? payload)
    {
        var run = Run(
        [
            "translate-mod", "--project", PathOf("recomp.yml"), "--profile", "retro-rewind",
            "--base-manifest", PathOf("missing.json"), "--base-translation-output-metadata", Metadata,
            "--code-pul", PathOf("mod/Binaries/Code.pul"), "--out", PathOf("out"),
            .. payload is null ? ["--skip-retro-wfc"] : PayloadArguments(payload)
        ]);
        Assert.NotEqual(0, run.ExitCode);
        return !run.Error.Contains("Retranslate the base", StringComparison.Ordinal);
    }

    private static string[] PayloadArguments(string? payload) =>
        payload is null ? [] : ["--retro-wfc-payload", payload];

    private CliRun Run(params string[] arguments) => CliRun.Invoke(_root, arguments);

    private IReadOnlyList<uint> CallerDependencies() => BaseTranslationOutputMetadataFile.Read(Metadata)
        .Functions.Single(static function => function.EntryPoint == Caller).Build!.DirectCallDependencies;
}
