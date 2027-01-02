using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

/// <summary>both setups write their folders into the settings of the player.</summary>
public sealed class RuntimeConfigurationTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-config-").FullName;

    private string Config => Path.Combine(_root, RuntimeConfiguration.ConfigFileName);

    public void Dispose() => Directory.Delete(_root, recursive: true);

    [Theory, InlineData("[paths]", "dvd_root"), InlineData("[ 'paths' ]", "\"dvd_root\"")]
    public void APathIsReplacedInPlace(string table, string key)
    {
        string Settings(string path) => $"# top\n[video]\nwidescreen = true # keep\n\n{table}\n  {key}=\"{path}\" # note\nother = 1\n";
        File.WriteAllText(Config, Settings("old"));
        RuntimeConfiguration.SetDvdRoot(Config, _root);
        Assert.Equal(Settings(_root.Replace("\\", "\\\\")), File.ReadAllText(Config));
        Assert.Equal(_root, RuntimeConfiguration.GetResolvedPath(Config, "dvd_root"));
    }

    [Theory]
    [InlineData("[paths]\ndvd_root = \"D:\\Games\\DATA\"\n")]
    [InlineData("[paths]\nretro_rewind_root = 123\n")]
    [InlineData("# settings\npaths = false\n")]
    public void ARepairNeverReplacesSettingsItCanNotRead(string settings)
    {
        File.WriteAllText(Config, settings);
        var error = Assert.Throws<InvalidDataException>(() => RuntimeConfiguration.SetRetroRewindRoot(Config, _root));
        Assert.Contains("line 2", error.Message);
        Assert.Equal(settings, File.ReadAllText(Config));
    }
}
