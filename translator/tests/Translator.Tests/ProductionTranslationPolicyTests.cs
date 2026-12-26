using Translator.Cli.Configuration;

namespace Translator.Tests;

public sealed class ProductionTranslationPolicyTests
{
    [Theory]
    [InlineData("mkwii", "RMCPD00")]
    [InlineData("mkwii-ntsc-u", "RMCED00")]
    [InlineData("mkwii-ntsc-j", "RMCJD00")]
    public void ProjectPreservesReleasePathsAndPayload(string id, string payload)
    {
        var root = ProjectPathsForTests.FindRepositoryRoot();
        var project = TranslationProjectConfig.Parse(Path.Combine(root, "projects", id, "recomp.yml"));
        var output = project.Output;
        var generated = Path.Combine(root, "generated");
        Assert.Equal(generated, output.Root);
        Assert.Equal(Path.Combine(generated, "functions"), output.Functions);
        Assert.Equal(Path.Combine(generated, "RuntimeConfig.h"), output.RuntimeConfig);
        Assert.Equal(Path.Combine(generated, "data_sections_init.cpp"), output.DataInitializer);
        Assert.Equal(Path.Combine(root, "build", "base", "mkwii_base_manifest.json"), output.BaseManifest);

        var profile = project.Profiles["retro-rewind"];
        Assert.Equal(Path.Combine(root, "build", "mods", "retro_rewind_full_cpp"), profile.Output);
        Assert.Equal($"https://rwfc.net/api/wfc/payload?g={payload}", profile.RetroWfcPayload);
    }
}
