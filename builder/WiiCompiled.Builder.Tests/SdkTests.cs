using System.Runtime.InteropServices;
using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Builder.Tests;

public sealed class SdkTests : IDisposable
{
    private readonly TestFiles _files = new();
    private readonly FakeTools _tools = new();

    public void Dispose() => _files.Dispose();

    private async Task<BuildError> CheckFails() =>
        (await Assert.ThrowsAsync<BuildException>(() => GameBuilder.CheckSdkAsync(_files.Sdk, _tools.Host, default))).Error;

    [Fact]
    public async Task A_complete_sdk_passes_and_every_tool_was_started()
    {
        var (sdk, cpu) = await GameBuilder.CheckSdkAsync(_files.Sdk, _tools.Host, default);
        Assert.Equal("1.2.3", sdk.Info.Version);
        Assert.Equal(CpuLevel.V3, cpu);
        Assert.Equal(["fastgen", SdkPlatform.Current.Linker, "nodtool", "translator"], _tools.Calls.Select(call => call.Name).Order(StringComparer.Ordinal));
    }

    [Fact]
    public async Task A_changed_or_missing_file_is_found()
    {
        var path = Path.Combine(_files.Sdk, "lib", "v3", "helpers.txt");
        File.WriteAllText(path, "changed");
        Assert.Equal(BuildError.SdkDamaged, await CheckFails());
        File.Delete(path);
        Assert.Equal(BuildError.SdkDamaged, await CheckFails());
    }

    [Theory]
    [InlineData("schema", 1)]
    [InlineData("rid", "other")]
    [InlineData("netplay", null)]
    [InlineData("files", null)]
    [InlineData("games", null)]
    public void A_description_that_makes_no_sense_is_refused(string key, object? value)
    {
        _files.WriteSdk(info => { info[key] = value; return info; });
        Assert.Equal(BuildError.SdkDamaged, Assert.Throws<BuildException>(() => Sdk.Open(_files.Sdk)).Error);
    }

    [Fact]
    public void A_missing_description_is_refused()
    {
        File.Delete(Path.Combine(_files.Sdk, "sdk.json"));
        Assert.Equal(BuildError.SdkDamaged, Assert.Throws<BuildException>(() => Sdk.Open(_files.Sdk)).Error);
    }

    [Fact]
    public void Every_kind_of_computer_has_its_own_sdk()
    {
        var found = new[] { OSPlatform.Windows, OSPlatform.Linux, OSPlatform.OSX }
            .SelectMany(system => new[] { Architecture.X64, Architecture.Arm64 }, SdkPlatform.Find)
            .Select(platform => platform == null ? null : $"{platform.Rid} {platform.Target} {platform.Linker}");
        Assert.Equal(["win-x64 windows ld.lld", null, "linux-x64 linux ld.lld", "linux-arm64 linux ld.lld", null, "osx-arm64 macos ld64.lld"], found);
    }

    [Fact]
    public void An_arm_sdk_has_one_processor_level()
    {
        _files.WriteSdk(info => { info["cpus"] = new[] { "arm64" }; return info; });
        var sdk = Sdk.Open(_files.Sdk);
        Assert.Equal(CpuLevel.Arm64, sdk.SelectCpu(null, () => CpuLevel.Arm64));
        Assert.Equal(("arm64", "arm64"), (Sdk.ShortName(CpuLevel.Arm64), Sdk.LongName(CpuLevel.Arm64)));
        Assert.Equal(BuildError.Unsupported, Assert.Throws<BuildException>(() => sdk.SelectCpu(CpuLevel.V2, () => CpuLevel.Arm64)).Error);
    }

    [Fact]
    public void The_processor_level_follows_the_computer_the_sdk_and_the_choice()
    {
        var sdk = Sdk.Open(_files.Sdk);
        Assert.Equal(CpuLevel.V3, sdk.SelectCpu(null, () => CpuLevel.V3));
        Assert.Equal(CpuLevel.V2, sdk.SelectCpu(null, () => CpuLevel.V2));
        Assert.Equal(CpuLevel.V2, sdk.SelectCpu(CpuLevel.V2, () => CpuLevel.V3));

        _files.WriteSdk(info => { info["cpus"] = new[] { "v2" }; return info; });
        sdk = Sdk.Open(_files.Sdk);
        Assert.Equal(CpuLevel.V2, sdk.SelectCpu(null, () => CpuLevel.V3));
        Assert.Equal(BuildError.Unsupported, Assert.Throws<BuildException>(() => sdk.SelectCpu(CpuLevel.V3, () => CpuLevel.V3)).Error);
    }
}
