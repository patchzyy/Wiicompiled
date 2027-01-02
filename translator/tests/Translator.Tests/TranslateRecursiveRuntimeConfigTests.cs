using Translator.Core;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Xunit;

namespace Translator.Tests;

public sealed class TranslateRecursiveRuntimeConfigTests : IDisposable
{
    private const uint Entry = 0x80001000;
    private readonly string _root = Path.Combine(Path.GetTempPath(), $"translator-recursive-{Guid.NewGuid():N}");

    public TranslateRecursiveRuntimeConfigTests() => Directory.CreateDirectory(Path.Combine(_root, "Assets"));

    public void Dispose() => Directory.Delete(_root, recursive: true);

    [Fact]
    public void CallbackDiscoveryFollowsBuiltAddresses()
    {
        Translate(
            SyntheticDolFactory.Text(0, Entry,
                0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                0x3D808001u, // lis r12,0x8001
                0x3BEC0128u, // addi r31,r12,0x128 leaves in another register
                0x3BCC0124u, // addi r30,r12,0x124 points inside a function
                0x42800004u, // bc 20,0,+4
                0x386C0120u, // addi r3,r12,0x120
                0x48000021u, // bl 0x80001040
                0x386C0140u, // r12 is volatile across the call
                0x4E800020u),
            SyntheticDolFactory.Text(1, Entry + 0x40, 0x39800000u, 0x4E800020u),
            SyntheticDolFactory.Text(2, 0x80010120u, 0x38600001u, 0x4E800020u, 0x80630004u, 0x4E800020u),
            SyntheticDolFactory.Text(3, 0x80010140u, 0x38600002u, 0x4E800020u));

        Assert.True(File.Exists(Path.Combine(_root, "out", "func_80010120.cpp")));
        Assert.True(File.Exists(Path.Combine(_root, "out", "func_80010128.cpp")));
        Assert.False(File.Exists(Path.Combine(_root, "out", "func_80010124.cpp")));
        Assert.False(File.Exists(Path.Combine(_root, "out", "func_80010140.cpp")));
    }

    [Fact]
    public void SwitchCasesStayInsideTheLoopThatOwnsThem()
    {
        Translate(
            SyntheticDolFactory.Text(0, Entry,
                0x3C208001u, 0x3C408000u, 0x3DA08000u, // lis r1, r2 and r13
                0x48000035u, 0x4E800020u), // bl 0x80001040; blr
            SyntheticDolFactory.Text(1, Entry + 0x40,
                0x9421FFF0u, 0x3FE08000u, // stwu r1,-16(r1); lis r31,0x8000
                0x80030000u, 0x28000001u, 0x41810020u, // lwz r0,0(r3); cmplwi r0,1; bgt 0x80001070
                0x389F2000u, 0x5400103Au, 0x7C84002Eu, // addi r4,r31,0x2000; slwi r0,r0,2; lwzx r4,r4,r0
                0x7C8903A6u, 0x4E800420u, // mtctr r4; bctr
                0x90050000u, 0x4BFFFFDCu, // stw r0,0(r5); b 0x80001048
                0x38210010u, 0x4E800020u), // addi r1,r1,16; blr
            SyntheticDolFactory.Data(0, 0x80002000u, 0x80, 0x00, 0x10, 0x68, 0x80, 0x00, 0x10, 0x70));

        Assert.False(File.Exists(Path.Combine(_root, "out", "func_80001068.cpp")));
        Assert.False(File.Exists(Path.Combine(_root, "out", "func_80001048.cpp")));
        Assert.Contains("goto loc_80001068;",
            File.ReadAllText(Path.Combine(_root, "out", "func_80001040.cpp")), StringComparison.Ordinal);
    }

    [Fact]
    public void FunctionsThatNeedTheContextKeepTheOrdinaryCall()
    {
        Translate(
            SyntheticDolFactory.Text(0, Entry,
                0x9421FFF0u, 0x7C0802A6u, 0x90010014u, // stwu r1,-16(r1); mflr r0; stw r0,20(r1)
                0x4800003Du, // bl 0x80001048
                0x48000019u, // bl 0x80001028
                0x2C030000u, // cmpwi r3,0
                0x80010014u, 0x7C0803A6u, 0x38210010u, 0x4E800020u,
                0x48000009u, 0x4E800020u, // bl 0x80001030; blr
                0x4800000Du, 0x2C000000u, 0x4E800020u, // bl 0x8000103c; cmpwi r0,0; blr
                0x9421FFF0u, 0x806D0000u, 0x4E800020u, // stwu r1,-16(r1); lwz r3,0(r13); blr
                0x3C208001u, 0x3C408000u, 0x3DA08000u, 0x4E800020u)); // lis r1, r2 and r13

        Assert.Contains("InvokeDirectCpu<0x80001030u>(ctx);",
            File.ReadAllText(Path.Combine(_root, "out", "func_80001028.cpp")), StringComparison.Ordinal);
    }

    [Fact]
    public void RepeatedRunsReuseUnchangedOutputsAndPruneStaleFiles()
    {
        // lis r1, r2 and r13; nop; blr
        var section = SyntheticDolFactory.Text(0, Entry, 0x3C208001u, 0x3C408000u, 0x3DA08000u, 0x60000000u, 0x4E800020u);
        Translate(section);

        var functions = Path.Combine(_root, "out");
        var metadataPath = Path.Combine(_root, "metadata.json");
        var metadata = BaseTranslationOutputMetadataFile.Read(metadataPath);
        Assert.Equal(TranslationQualityMetadata.Clean, metadata.Quality);
        Assert.Single(metadata.Functions);
        var generated = Assert.Single(Directory.GetFiles(functions, "*.cpp"));
        var unchanged = new DateTime(2004, 5, 6, 7, 8, 10, DateTimeKind.Utc);
        File.SetLastWriteTimeUtc(generated, unchanged);
        File.SetLastWriteTimeUtc(metadataPath, unchanged);

        // a file that is already there is no hint for where a function starts
        var stale = Path.Combine(functions, $"func_{Entry + 4:X8}.cpp");
        File.WriteAllText(stale, "// stale");
        Translate(section);
        Assert.Equal(unchanged, File.GetLastWriteTimeUtc(generated));
        Assert.Equal(unchanged, File.GetLastWriteTimeUtc(metadataPath));

        var unlisted = Path.Combine(functions, "unlisted.cpp");
        File.WriteAllText(unlisted, "// not translator-owned");
        BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadataPath, BaseTranslationOutputMetadata.Create(
            [.. metadata.Functions, new BaseTranslationFunctionMetadata(Path.GetFileName(stale), 8, new string('e', 64), Entry + 4, [])],
            TranslationQualityMetadata.Clean));
        Run("--prune-stale");
        Assert.False(File.Exists(stale));
        Assert.True(File.Exists(unlisted));
    }

    private void Translate(params SyntheticDolFactory.SectionSpec[] sections)
    {
        var dol = Path.Combine(_root, "Assets", "main.dol");
        File.WriteAllBytes(dol, SyntheticDolFactory.CreateBytes(Entry, sections: sections));
        File.WriteAllLines(Path.Combine(_root, "MAP.txt"), [$"{Entry:X8} entry", .. GuestSaveRestoreThunkTestDefaults.MapLines]);
        File.WriteAllText(Path.Combine(_root, "recomp.yml"), $"""
            game_id: TESP01
            dol_sha256: {ChecksumUtilities.Sha256HexOfFile(dol)}
            """);
        Run();
    }

    private void Run(params string[] extra)
    {
        var run = CliRun.Invoke(_root,
        [
            "translate-recursive", $"0x{Entry:X8}", "--project", Path.Combine(_root, "recomp.yml"),
            "--outdir", "out", "--output-metadata", "metadata.json", .. extra
        ]);
        Assert.True(run.ExitCode == 0, run.Output + run.Error);
    }
}
