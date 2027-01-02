using System.ComponentModel;
using System.Diagnostics;
using System.Text.Json;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

public sealed class ProductTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-products-").FullName;
    private readonly FakeSdk _sdk = new();
    private readonly RecordingReporter _reporter = new();
    private int _scratch;

    private ProductFolders Folders => new(Path.Combine(_root, "sdk"), Path.Combine(_root, "DATA"),
        Path.Combine(_root, "Base"), Path.Combine(_root, "RetroRewind"));

    private string Pack => Path.Combine(_root, "sd", "RetroRewind6");

    public ProductTests()
    {
        FakeSdk.WriteSdk(Folders.Sdk);
        FakeSdk.WriteGame(Folders.GameData);
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"));
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);

    private string NewScratch() => Directory.CreateDirectory(Path.Combine(_root, $"scratch{_scratch++}")).FullName;

    private string Payload(string content = "payload") => FakeSdk.Write(Path.Combine(_root, "payload.bin"), content);

    private Task<RetroRewindPack> ResolveAsync(string scratch) => RetroRewindPack.ResolveAsync(_sdk.Tools, Folders.Sdk, Folders.GameData, Pack,
        Path.Combine(scratch, "pack.json"), ProductInspector.InstalledPack(Folders.RetroRewind), default);

    /// <summary>builds what is needed and puts it in place, like a setup does.</summary>
    private async Task<ProductKind[]> UpdateAsync(bool retro = true, string? payload = null, bool recorded = false)
    {
        var scratch = NewScratch();
        var products = await new ProductUpdater(_sdk.Tools, _reporter).UpdateAsync(new UpdateRequest(Folders, scratch)
        {
            RetroRewind = retro ? new RetroRewindInputs(await ResolveAsync(scratch), payload) : null,
            RetroRewindRecorded = recorded
        }, default);
        foreach (var product in products)
        {
            if (Directory.Exists(Folders.Of(product.Kind))) Directory.Delete(Folders.Of(product.Kind), recursive: true);
            Directory.Move(product.Folder, Folders.Of(product.Kind));
        }
        return products.Select(product => product.Kind).ToArray();
    }

    private Task<ProductState> CheckRetroAsync(bool recorded = true, WantedPayload? payload = null)
    {
        var scratch = NewScratch();
        return new ProductInspector(_sdk.Tools, Folders).CheckRetroRewindAsync(recorded, _ => ResolveAsync(scratch), payload, default);
    }

    private Task<ProductState> CheckBaseAsync() => new ProductInspector(_sdk.Tools, Folders).CheckBaseAsync(default);

    [Fact]
    public async Task BuildsBothOnceAndThenNothing()
    {
        Assert.Equal([ProductKind.Base, ProductKind.RetroRewind], await UpdateAsync(payload: Payload()));
        Assert.Null(_sdk.Builds[0].Mod);
        Assert.NotNull(_sdk.Builds[1].Payload);
        Assert.Empty(await UpdateAsync(payload: Payload()));
        Assert.Equal(ProductStatus.Current, (await CheckBaseAsync()).Status);
        var retro = await CheckRetroAsync();
        Assert.Equal(ProductStatus.Current, retro.Status);
        Assert.Equal(["add r64 reg"], retro.UnprovenKinds);
    }

    [Fact]
    public async Task OnlyBuildsTheBaseGameWithoutRetroRewind()
    {
        Assert.Equal([ProductKind.Base], await UpdateAsync(retro: false));
        Assert.Equal(ProductStatus.Absent, (await CheckRetroAsync(recorded: false)).Status);
        Assert.Equal(ProductStatus.Broken, (await CheckRetroAsync(recorded: true)).Status);
        // looking for a mod nobody has would only cost time
        Assert.Empty(_sdk.Translations);
    }

    [Fact]
    public async Task AnotherSdkRebuildsEverything()
    {
        await UpdateAsync();
        FakeSdk.WriteSdk(Folders.Sdk, "2");
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckBaseAsync()).Status);
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckRetroAsync()).Status);
        Assert.Equal([ProductKind.Base, ProductKind.RetroRewind], await UpdateAsync());
    }

    [Theory]
    [InlineData("player")]
    // the sdk's files did not fit
    [InlineData(null)]
    public async Task ReplacedProgramUsesTheDiscVersionWhenIdentifyingTheSdk(string? version)
    {
        var original = new string('a', 64);
        var replacement = new string('b', 64);
        var data = new string('d', 64);
        var versions = new Dictionary<string, SdkGameVersion> { ["player"] = new(original, data) };
        var sdk = Sdk.Open(Folders.Sdk).Info with { Games = new Dictionary<string, SdkGame> { ["RMC"] = new("code", versions) } };
        var options = new JsonSerializerOptions { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };
        FakeSdk.Write(Path.Combine(Folders.Sdk, Sdk.FileName), JsonSerializer.Serialize(sdk, options));
        await UpdateAsync();
        var program = new BuildProgram("player", replacement, original, "", version, data, "player.exe", "");
        void WriteRecord(BuildProgram built) => FakeSdk.Write(Path.Combine(Folders.RetroRewind, BuildRecord.FileName),
            JsonSerializer.Serialize(BuildRecord.Read(Folders.RetroRewind)! with { Programs = [built] }, options));
        WriteRecord(program);

        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul: "new code");
        Assert.Equal(ProductStatus.CodePulChanged, (await CheckRetroAsync()).Status);
        // nothing tells which program of the disc this was
        WriteRecord(program with { DiscDol = null, Data = null });
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckRetroAsync()).Status);
        WriteRecord(program);
        versions["player"] = new(original, new string('e', 64));
        FakeSdk.Write(Path.Combine(Folders.Sdk, Sdk.FileName), JsonSerializer.Serialize(sdk, options));
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckRetroAsync()).Status);
    }

    [Fact]
    public async Task AnotherProcessorRebuildsEverything()
    {
        await UpdateAsync();
        _sdk.Cpu = X86CpuProfile.V2;
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckBaseAsync()).Status);
    }

    [Fact]
    public async Task TheReasonFollowsWhatChangedInRetroRewind()
    {
        await UpdateAsync(payload: Payload());
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), xml: "new xml");
        Assert.Equal(ProductStatus.CompileInputsChanged, (await CheckRetroAsync()).Status);
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul: "new code");
        Assert.Equal(ProductStatus.CodePulChanged, (await CheckRetroAsync()).Status);
        Assert.Equal([ProductKind.RetroRewind], await UpdateAsync(payload: Payload()));
    }

    [Fact]
    public async Task NewTracksNeedNoBuildButANewDescription()
    {
        string Description() => File.ReadAllText(ProductInspector.InstalledPack(Folders.RetroRewind));
        Task<ProductState> RefreshAsync() => new ProductInspector(_sdk.Tools, Folders)
            .RefreshRetroRewindAsync(true, Pack, Path.Combine(_root, "Config.toml"), default);
        await UpdateAsync();
        var before = Description();
        var track = FakeSdk.Write(Path.Combine(Pack, "Tracks", "1.szs"), "track");
        Assert.Equal(ProductStatus.Current, (await RefreshAsync()).Status);
        Assert.Contains("Tracks/1.szs", Description());

        // an undone update
        File.Delete(track);
        Assert.Empty(await UpdateAsync());
        Assert.Equal(before, Description());

        // another code belongs to a build that doesn't exist yet
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul: "new code");
        Assert.Equal(ProductStatus.CodePulChanged, (await RefreshAsync()).Status);
        Assert.Equal(before, Description());
    }

    private string Track => Path.Combine(Pack, "Tracks", "1.szs");

    private string Saved(string name) => Path.Combine(Folders.RetroRewind, "inputs", name);

    private void WriteCode(string codePul) => FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul);

    private Task<ProductState> RefreshAsync(RestoredBuilds restored = RestoredBuilds.Honor, string? pack = null) =>
        new ProductInspector(_sdk.Tools, Folders) { Restored = restored }
            .RefreshRetroRewindAsync(true, pack ?? Pack, Path.Combine(_root, "Config.toml"), default);

    private Task<ProductState> GoBackAsync() => RefreshAsync(RestoredBuilds.Accept);

    private static string[] Snapshot(string folder) => Directory.EnumerateFiles(folder, "*", SearchOption.AllDirectories)
        .Order(StringComparer.Ordinal).Select(path => $"{path} {FakeSdk.Hash(path)} {File.GetLastWriteTimeUtc(path).Ticks}").ToArray();

    /// <summary>a build whose Retro Rewind got another Code.pul since.</summary>
    private async Task BuildOlderCodeAsync()
    {
        FakeSdk.Write(Track, "track");
        await UpdateAsync(payload: Payload());
        WriteCode("new code");
        Assert.Equal(ProductStatus.CodePulChanged, (await RefreshAsync()).Status);
    }

    private static string? SavedCodeOf(ProductState state)
    {
        var start = new ProcessStartInfo("game");
        start.Environment[ProductState.SavedCodeVariable] = "inherited";
        state.ApplyTo(start);
        return start.Environment.TryGetValue(ProductState.SavedCodeVariable, out var value) ? value : null;
    }

    [Fact]
    public async Task AnOlderBuildRunsWithItsSavedCode()
    {
        await BuildOlderCodeAsync();
        var (mod, build) = (Snapshot(Pack), Snapshot(Folders.RetroRewind));
        var restored = await GoBackAsync();
        Assert.Equal((ProductStatus.Current, "1"), (restored.Status, SavedCodeOf(restored)));
        // every start of a launcher asks again
        for (var i = 0; i < 2; i++)
        {
            var state = await RefreshAsync();
            Assert.Equal((ProductStatus.Current, true, true, "1"), (state.Status, state.Restored, state.UsesSavedCode, SavedCodeOf(state)));
        }
        Assert.Equal(mod, Snapshot(Pack));
        Assert.Equal(build, Snapshot(Folders.RetroRewind).Where(file => !file.Contains(RestoredBuild.FileName)));

        // an update never uses the saved code
        Assert.Equal([ProductKind.RetroRewind], await UpdateAsync(payload: Payload()));
        var updated = await RefreshAsync();
        Assert.Equal((ProductStatus.Current, false, (string?)null), (updated.Status, updated.Restored, SavedCodeOf(updated)));
        Assert.Equal("new code", File.ReadAllText(Saved("files/RetroRewind6/Binaries/Code.pul")));
    }

    [Fact]
    public async Task AnUpdateAlsoForgetsABuildWithTheSameCode()
    {
        await UpdateAsync(payload: Payload());
        var state = await GoBackAsync();
        Assert.Equal((ProductStatus.Current, true, false, (string?)null), (state.Status, state.Restored, state.UsesSavedCode, SavedCodeOf(state)));
        // ordinary checks follow new tracks as always
        FakeSdk.Write(Track, "track");
        Assert.True((await RefreshAsync()).Restored);
        Assert.Contains("Tracks/1.szs", File.ReadAllText(Saved("pack.json")));
        Assert.Empty(await UpdateAsync(payload: Payload()));
        Assert.False((await RefreshAsync()).Restored);
    }

    [Fact]
    public async Task GoingForwardMakesANormalBuildAgain()
    {
        await BuildOlderCodeAsync();
        await GoBackAsync();
        var older = Path.Combine(_root, "older");
        Directory.Move(Folders.RetroRewind, older);
        await UpdateAsync(payload: Payload());
        Task<ProductState> ReplaceAsync(string installed) =>
            new ProductInspector(_sdk.Tools, Folders) { Restored = RestoredBuilds.Accept, Replaces = installed }
                .RefreshRetroRewindAsync(true, Pack, Path.Combine(_root, "Config.toml"), default);
        // it went back itself once, and now it takes the place of the older one
        Assert.True((await GoBackAsync()).Restored);
        Assert.Equal((ProductStatus.Current, false), ((await ReplaceAsync(older)).Status, (await RefreshAsync()).Restored));

        // the newest code came after both, so this one still needs its own
        WriteCode("newest code");
        Assert.True((await ReplaceAsync(older)).UsesSavedCode);

        WriteCode("new code");
        RestoredBuild.Forget(older);
        Assert.True((await ReplaceAsync(older)).Restored);
        Assert.False((await ReplaceAsync(Path.Combine(_root, "nothing"))).Restored);
    }

    [Theory, InlineData("code"), InlineData("new code")]
    public async Task GoingBackNeedsTheSameOtherFiles(string codePul)
    {
        await BuildOlderCodeAsync();
        WriteCode(codePul);
        var before = Snapshot(Folders.RetroRewind);
        var added = Path.Combine(Pack, "Tracks", "2.szs");
        foreach (var (change, name) in new (Action, string)[]
                 {
                     (() => File.WriteAllText(Track, "other"), "Tracks/1.szs"), (() => File.Delete(Track), "Tracks/1.szs"),
                     (() => { File.WriteAllText(Track, "track"); File.WriteAllText(added, "track"); }, "Tracks/2.szs")
                 })
        {
            change();
            var state = await GoBackAsync();
            Assert.Equal(ProductStatus.CompileInputsChanged, state.Status);
            Assert.Contains(name, state.Detail);
            Assert.Equal(before, Snapshot(Folders.RetroRewind));
        }
        File.Delete(added);
        Assert.Equal(ProductStatus.Current, (await GoBackAsync()).Status);
    }

    [Theory]
    [InlineData("files/RetroRewind6/Binaries/Code.pul"), InlineData("files/RetroRewind6/xml/RetroRewind6.xml")]
    [InlineData("payload.bin"), InlineData("pack.json")]
    public async Task GoingBackNeedsEverySavedFile(string name)
    {
        await BuildOlderCodeAsync();
        var content = File.ReadAllText(Saved(name));
        foreach (var damage in new Action[] { () => File.WriteAllText(Saved(name), "damage"), () => File.Delete(Saved(name)) })
        {
            damage();
            Assert.True((await GoBackAsync()).ActionRequired);
            Assert.False(File.Exists(Path.Combine(Folders.RetroRewind, RestoredBuild.FileName)));
        }
        File.WriteAllText(Saved(name), content);
        Assert.Equal(ProductStatus.Current, (await GoBackAsync()).Status);
        // also when it breaks later
        File.WriteAllText(Saved(name), "damage");
        Assert.True((await RefreshAsync()).ActionRequired);
    }

    [Fact]
    public async Task ARestoredBuildStaysUntilSomethingChangesAgain()
    {
        await BuildOlderCodeAsync();
        await GoBackAsync();
        WriteCode("newest code");
        Assert.Equal(ProductStatus.CodePulChanged, (await RefreshAsync()).Status);
        WriteCode("new code");
        File.WriteAllText(Track, "other");
        Assert.Equal(ProductStatus.CodePulChanged, (await RefreshAsync()).Status);
        File.WriteAllText(Track, "track");
        FakeSdk.WriteSdk(Folders.Sdk, "2");
        Assert.Equal(ProductStatus.ToolkitChanged, (await RefreshAsync()).Status);
        FakeSdk.WriteSdk(Folders.Sdk);
        Assert.True((await RefreshAsync()).UsesSavedCode);

        // the folder has the code of this build again
        WriteCode("code");
        var state = await RefreshAsync();
        Assert.Equal((ProductStatus.Current, false), (state.Status, state.UsesSavedCode));
    }

    [Fact]
    public async Task ARestoredBuildFollowsAMovedRetroRewind()
    {
        await BuildOlderCodeAsync();
        await GoBackAsync();
        var moved = Path.Combine(_root, "other drive");
        Directory.Move(Path.Combine(_root, "sd"), moved);
        Assert.True((await RefreshAsync(pack: Path.Combine(moved, "RetroRewind6"))).UsesSavedCode);
        var saved = RetroRewindPack.Read(Saved("pack.json"));
        Assert.Equal((moved, FakeSdk.Hash(Saved("files/RetroRewind6/Binaries/Code.pul"))), (saved.Root, saved.CodePulSha256));
    }

    [Fact]
    public async Task ABuildOfAnotherSdkCanComeBack()
    {
        await UpdateAsync(payload: Payload());
        FakeSdk.WriteSdk(Folders.Sdk, "2");
        WriteCode("new code");
        var inspector = new ProductInspector(_sdk.Tools, Folders) { Restored = RestoredBuilds.Accept };
        _sdk.Cpu = X86CpuProfile.V2;
        Assert.Equal(ProductStatus.ToolkitChanged, (await inspector.CheckBaseAsync(default)).Status);
        Assert.Equal(ProductStatus.ToolkitChanged, (await GoBackAsync()).Status);
        _sdk.Cpu = X86CpuProfile.V3;
        Assert.Equal(ProductStatus.Current, (await inspector.CheckBaseAsync(default)).Status);
        Assert.Equal(ProductStatus.Current, (await GoBackAsync()).Status);
        Assert.Equal((true, true), ((await CheckBaseAsync()).Restored, (await RefreshAsync()).UsesSavedCode));

        FakeSdk.WriteSdk(Folders.Sdk, "3");
        Assert.Equal((ProductStatus.ToolkitChanged, ProductStatus.ToolkitChanged), ((await CheckBaseAsync()).Status, (await RefreshAsync()).Status));
        FakeSdk.Write(Path.Combine(Folders.GameData, "sys", "main.dol"), "other game");
        Assert.Equal(ProductStatus.Blocked, (await inspector.CheckBaseAsync(default)).Status);
    }

    [Fact]
    public async Task SavedCodeFollowsAChangeThatIsNotTranslated()
    {
        await UpdateAsync();
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), xml: "xml\n");
        Assert.Equal(ProductStatus.Current, (await RefreshAsync()).Status);
        Assert.Equal("xml\n", File.ReadAllText(Saved("files/RetroRewind6/xml/RetroRewind6.xml")));
        WriteCode("new code");
        Assert.Equal(ProductStatus.Current, (await GoBackAsync()).Status);
    }

    [Fact]
    public void AnotherTranslatorMaySeeOtherFilesAsCode()
    {
        static RetroRewindPack Describe(params RetroRewindFile[] files) => new("", "", "", "", files);
        var saved = Describe(new("a", "1", true), new("b", "1", false));
        Assert.Null(saved.FindOtherAsset(Describe(new("a", "2", false), new("b", "1", true), new("c", "1", true))));
        Assert.Equal("b", saved.FindOtherAsset(Describe(new("a", "1", true), new("b", "2", true))));
        Assert.Equal("c", saved.FindOtherAsset(Describe(new("a", "1", true), new("b", "1", false), new("c", "1", false))));
    }

    [Theory, InlineData("../Code.pul"), InlineData("/Code.pul"), InlineData("a\\\\b"), InlineData("C:/b")]
    public void ADescriptionStaysInItsFolder(string path)
    {
        var description = FakeSdk.Write(Path.Combine(_root, "pack.json"), $$"""
            {"root":"x","code":"y","files":[{"path":"RetroRewind6/Binaries/Code.pul","sha256":"z","code":true},{"path":"{{path}}","sha256":"z","code":true}]}
            """);
        Assert.Throws<PackUnusableException>(() => RetroRewindPack.Read(description));
    }

    [Fact]
    public async Task ThePayloadDecidesToo()
    {
        await UpdateAsync(payload: Payload());
        Assert.Equal(ProductStatus.PayloadChanged, (await CheckRetroAsync(payload: new WantedPayload(null))).Status);
        Assert.Equal(ProductStatus.PayloadChanged, (await CheckRetroAsync(payload: new WantedPayload(Payload("new")))).Status);
        Assert.Equal([ProductKind.RetroRewind], await UpdateAsync(payload: Payload("new")));
        File.Delete(Path.Combine(Folders.RetroRewind, "inputs", "payload.bin"));
        Assert.Equal(ProductStatus.PayloadChanged, (await CheckRetroAsync()).Status);
        Assert.Equal([ProductKind.RetroRewind], await UpdateAsync());
        Assert.Null(ProductInspector.InstalledPayload(Folders.RetroRewind));
    }

    [Fact]
    public async Task ProductsOfTheOldBuilderAreMadeAgain()
    {
        foreach (var kind in new[] { ProductKind.Base, ProductKind.RetroRewind })
            FakeSdk.Write(Path.Combine(Folders.Of(kind), ProductInspector.ExecutableName(kind)), new string('x', 70_000));
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckBaseAsync()).Status);
        Assert.Equal(ProductStatus.ToolkitChanged, (await CheckRetroAsync()).Status);
        Assert.Equal([ProductKind.Base, ProductKind.RetroRewind], await UpdateAsync());
    }

    [Fact]
    public async Task DamageIsNotCalledCurrent()
    {
        await UpdateAsync();
        var executable = Path.Combine(Folders.Base, ProductInspector.ExecutableName(ProductKind.Base));
        File.AppendAllText(executable, "changed");
        Assert.Equal(ProductStatus.Blocked, (await CheckBaseAsync()).Status);
        File.WriteAllText(executable, "");
        Assert.Equal(ProductStatus.Broken, (await CheckBaseAsync()).Status);
        Assert.Equal([ProductKind.Base], await UpdateAsync());

        var asset = Path.Combine(Folders.Base, FakeSdk.Asset);
        foreach (var damage in new Action[] { () => File.Delete(asset), () => File.WriteAllText(asset, "changed") })
        {
            damage();
            var state = await CheckBaseAsync();
            Assert.Equal(ProductStatus.Broken, state.Status);
            Assert.Contains(FakeSdk.Asset, state.Detail);
            Assert.Equal([ProductKind.Base], await UpdateAsync());
        }

        FakeSdk.Write(Path.Combine(Folders.GameData, "sys", "main.dol"), "other game");
        Assert.Equal(ProductStatus.Blocked, (await CheckBaseAsync()).Status);
        File.Delete(Path.Combine(Folders.GameData, "sys", "main.dol"));
        Assert.Equal(ProductStatus.Blocked, (await CheckBaseAsync()).Status);
        FakeSdk.WriteGame(Folders.GameData);
        Directory.Delete(Folders.Sdk, recursive: true);
        Assert.Equal(ProductStatus.Blocked, (await CheckBaseAsync()).Status);
    }

    [Fact]
    public async Task AnUnusablePackIsNamed()
    {
        await UpdateAsync();
        _sdk.Refusal = new ToolOutput(2, "warning\nThis pack uses cheat codes.\n");
        var state = await CheckRetroAsync();
        Assert.Equal((ProductStatus.InputsMissing, "This pack uses cheat codes."), (state.Status, state.Detail));
        var error = await Assert.ThrowsAsync<PackUnusableException>(() => UpdateAsync());
        Assert.Equal("This pack uses cheat codes.", error.Message);
        _sdk.Refusal = new ToolOutput(1, "disk error");
        Assert.Equal(ProductStatus.InputsMissing, (await CheckRetroAsync()).Status);
    }

    [Fact]
    public async Task OnlyASecondLookUsesTheOlderDescription()
    {
        await UpdateAsync();
        Assert.DoesNotContain("--previous", _sdk.Translations[0]);
        await CheckRetroAsync();
        Assert.Contains("--previous", _sdk.Translations[1]);
        Assert.Contains("retro-rewind", _sdk.Translations[1]);
    }

    [Fact]
    public async Task ABaseUpdateNeverLeavesAnOldRetroRewind()
    {
        await UpdateAsync();
        // its own folder may have changed, that is for the next repair
        FakeSdk.WriteRetroRewind(Path.Combine(_root, "sd"), codePul: "new code");
        Assert.Empty(await UpdateAsync(retro: false, recorded: true));
        FakeSdk.WriteSdk(Folders.Sdk, "2");
        var builds = _sdk.Builds.Count;
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => UpdateAsync(retro: false, recorded: true));
        Assert.Contains("Retro Rewind folder", error.Message);
        Assert.Equal(builds, _sdk.Builds.Count);
    }

    [Fact]
    public async Task SettingsNextToAProductStay()
    {
        await UpdateAsync();
        FakeSdk.Write(Path.Combine(Folders.Base, "config", "input.toml"), "mine");
        FakeSdk.WriteSdk(Folders.Sdk, "2");
        await UpdateAsync();
        Assert.Equal("mine", File.ReadAllText(Path.Combine(Folders.Base, "config", "input.toml")));
    }

    [Fact]
    public async Task ABuildThatIsChangedRightAwayIsNotUsed()
    {
        _sdk.OnBuilt = folder => File.Delete(Path.Combine(folder, ProductInspector.ExecutableName(ProductKind.Base)));
        await Assert.ThrowsAsync<InvalidOperationException>(() => UpdateAsync(retro: false));
        Assert.False(Directory.Exists(Folders.Base));
    }

    [Fact]
    public async Task ProgressCoversTheWholeRange()
    {
        await UpdateAsync();
        var percents = _reporter.Steps.Select(step => step.Percent).ToArray();
        Assert.Equal(percents.Order(), percents);
        Assert.Equal((10, 92), (percents[0], percents[^1]));
        Assert.Equal(["build-base", "build-retro"], _reporter.Steps.Select(step => step.Stage).Distinct());
        Assert.Contains(_reporter.Steps, step => step is { Percent: 51, Message: "Mario Kart Wii: Done" });
    }

    public static TheoryData<BuildError, int?, Type, string?> Errors => new()
    {
        { BuildError.SdkDamaged, null, typeof(ToolkitIntegrityException), "toolkit-integrity" },
        { BuildError.NoSpace, null, typeof(InsufficientDiskSpaceException), "disk-full" },
        { BuildError.FilesBlocked, 4551, typeof(AppControlBlockedException), "app-control-blocked" },
        { BuildError.FilesBlocked, 5, typeof(InvalidOperationException), null },
        { BuildError.BuildFailed, null, typeof(InvalidOperationException), null },
        { BuildError.ModUnusable, null, typeof(InvalidDataException), null },
        { BuildError.Cancelled, null, typeof(OperationCanceledException), null }
    };

    [Theory, MemberData(nameof(Errors))]
    public async Task BuildErrorsKeepTheirMeaning(BuildError error, int? windowsError, Type expected, string? code)
    {
        _sdk.OnBuild = _ => throw new BuildException(error, "a sentence", windowsError is { } number ? new Win32Exception(number) : null);
        var thrown = await Assert.ThrowsAsync(expected, () => UpdateAsync(retro: false));
        Assert.Equal("a sentence", thrown.Message);
        Assert.Equal(code, InstallFailureCodes.For(thrown));
    }

    [Fact]
    public void TheReportIsWhatWheelWizardReads()
    {
        var report = new ProductsReport("folder", new ProductState(ProductStatus.Current) { UnprovenKinds = ["kind"] },
            new ProductState(ProductStatus.CodePulChanged, "changed"));
        var json = JsonDocument.Parse(report.ToJson("1.0.0")).RootElement;
        Assert.Equal("products", json.GetProperty("type").GetString());
        Assert.Equal("1.0.0", json.GetProperty("setupVersion").GetString());
        Assert.Equal("folder", json.GetProperty("installDir").GetString());
        Assert.True(json.GetProperty("rebuildRequired").GetBoolean());
        Assert.Equal("current", json.GetProperty("base").GetProperty("status").GetString());
        Assert.Equal("kind", json.GetProperty("base").GetProperty("unprovenKinds")[0].GetString());
        Assert.Equal("code-pul-changed", json.GetProperty("retroRewind").GetProperty("status").GetString());
        Assert.Equal("changed", json.GetProperty("retroRewind").GetProperty("detail").GetString());
        Assert.False(json.GetProperty("retroRewind").GetProperty("restored").GetBoolean());
        Assert.False(json.GetProperty("retroRewind").GetProperty("modSnapshot").GetBoolean());
        json = JsonDocument.Parse((report with { RetroRewind = new ProductState(ProductStatus.Current) { Restored = true, UsesSavedCode = true } })
            .ToJson("1.0.0")).RootElement.GetProperty("retroRewind");
        Assert.True(json.GetProperty("restored").GetBoolean() && json.GetProperty("modSnapshot").GetBoolean());
        Assert.Equal(2, report.ExitCode);
        Assert.Equal(0, ProductsReport.Absent("folder").ExitCode);
    }
}
