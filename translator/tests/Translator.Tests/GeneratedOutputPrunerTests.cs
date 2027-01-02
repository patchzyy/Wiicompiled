using Translator.Core.Build;
using Translator.Core.Mods;

namespace Translator.Tests;

public sealed class GeneratedOutputPrunerTests
{
    [Fact]
    public void MetadataPruningRefusesPathOutsideOutputRoot()
    {
        var parent = Path.Combine(Path.GetTempPath(), "mkw_prune_test", Guid.NewGuid().ToString("N"));
        var root = Path.Combine(parent, "generated");
        Directory.CreateDirectory(root);
        var outside = Path.Combine(parent, "outside.cpp");
        File.WriteAllText(outside, "// user owned");
        try
        {
            var metadata = BaseTranslationOutputMetadata.Create([
                FunctionMetadata("../outside.cpp", 0x80001000)
            ], TranslationQualityMetadata.Clean);

            var result = GeneratedOutputPruner.Prune(root, new HashSet<string>(), metadata);

            Assert.Equal(0, result.RemovedFiles);
            Assert.Contains(result.Warnings, warning => warning.Contains("outside output root", StringComparison.Ordinal));
            Assert.True(File.Exists(outside));
        }
        finally
        {
            if (Directory.Exists(parent))
                Directory.Delete(parent, recursive: true);
        }
    }

    private static BaseTranslationFunctionMetadata FunctionMetadata(
        string relativePath,
        uint address)
    {
        var build = new BaseTranslationFunctionBuildMetadata(
            $"func_{address:X8}",
            true,
            0,
            [],
            null,
            1);
        return new BaseTranslationFunctionMetadata(
            relativePath,
            1,
            new string('b', 64),
            address,
            [],
            build);
    }
}
