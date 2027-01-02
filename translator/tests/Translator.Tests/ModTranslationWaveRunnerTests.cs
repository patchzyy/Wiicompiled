using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class ModTranslationWaveRunnerTests
{
    [Fact]
    public void Translate_NamesTheFunctionThatFailedAndKeepsTheOthers()
    {
        var image = TranslatorCppTestHarness.CreateImage((0x80004000, 0x4E800020)); // blr
        ModTranslationWork Work(uint address) => new(
            address, TranslationOptions.Default with { PreferredName = $"wave_{address:X8}" }, $"{address:X8}.cpp");
        var translator = new FunctionTranslator(image);

        var attempts = ModTranslationWaveRunner.Translate(
            () => translator, [Work(0x90000000), Work(0x80004000)], new ParallelOptions { MaxDegreeOfParallelism = 1 });

        Assert.NotNull(attempts[0].Result);
        Assert.Null(attempts[1].Result);
        Assert.StartsWith("0x90000000 wave_90000000: ", attempts[1].Error);
    }
}
