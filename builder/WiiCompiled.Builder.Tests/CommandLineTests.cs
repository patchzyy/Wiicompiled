using System.Text;
using System.Text.Json;
using WiiCompiled.Builder.Cli;
using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class CommandLineTests
{
    [Fact]
    public void Every_option_of_a_build_arrives()
    {
        var request = new Options(["game", "--disc", "d", "--out", "o", "--mod", "m", "--payload", "p", "--project", "r", "--sdk", "s", "--cpu", "v2",
            "--threads", "3", "--work", "w", "--keep-work", "--log", "l", "--progress", "json", "--cancel-on-stdin-close"]).Request();
        Assert.Equal(new BuildRequest("d", "o")
        {
            Mod = "m", Payload = "p", Project = "r", Sdk = "s", Cpu = X86CpuProfile.V2, Threads = 3, Work = "w", KeepWork = true, Log = "l"
        }, request);
    }

    [Theory]
    [InlineData("other")]
    [InlineData("game --out o")]
    [InlineData("game --disc d")]
    [InlineData("game --disc d --out")]
    [InlineData("game --disc d --out o --unknown")]
    [InlineData("game --disc d --disc d --out o")]
    [InlineData("game --disc d --out o --cpu v4")]
    [InlineData("game --disc d --out o --threads 0")]
    [InlineData("game --disc d --out o --progress xml")]
    [InlineData("check-sdk --disc d")]
    public void Mistakes_are_refused(string line) =>
        Assert.Equal(BuildError.Usage, Assert.Throws<BuildException>(() => new Options(line.Split(' ')).Request()).Error);

    [Fact]
    public async Task A_program_the_game_goes_without_is_a_warning()
    {
        using var files = new TestFiles();
        var tools = new FakeTools();
        tools.Skipped.Add("player.dol: no entry point");
        var result = await GameBuilder.BuildAsync(files.Request(), tools.Host, null, default);
        using var output = new MemoryStream();
        new Reporter(output, json: true).Result(result);
        using var warning = JsonDocument.Parse(Encoding.UTF8.GetString(output.ToArray()).Split('\n')[0]);
        Assert.Equal("missing-program", warning.RootElement.GetProperty("code").GetString());
        Assert.Contains("player.dol: no entry point", warning.RootElement.GetProperty("message").GetString());
    }

    [Fact]
    public void Launchers_get_one_json_object_per_line()
    {
        using var output = new MemoryStream();
        var reporter = new Reporter(output, json: true);
        reporter.Report(new BuildProgress(BuildStep.Translate, 0.25, "Übersetzen\n\"now\""));
        Assert.Equal(6, reporter.Fail(BuildError.NoSpace, "full", BuildStep.Link, "a.log"));

        var bytes = output.ToArray();
        Assert.Equal((byte)'{', bytes[0]);
        var lines = Encoding.UTF8.GetString(bytes).Split('\n', StringSplitOptions.RemoveEmptyEntries);
        Assert.Equal(2, lines.Length);
        Assert.Equal("""{"type":"progress","step":"translate","fraction":0.25,"message":"Übersetzen\n\"now\""}""", lines[0]);
        using var error = JsonDocument.Parse(lines[1]);
        Assert.Equal("no-space", error.RootElement.GetProperty("code").GetString());
        Assert.Equal("link", error.RootElement.GetProperty("step").GetString());
        Assert.Equal(6, error.RootElement.GetProperty("exitCode").GetInt32());
    }
}
