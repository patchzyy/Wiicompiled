using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;
using Xunit;

namespace WiiCompiled.Setup.Products.Tests;

public sealed class RetroWfcTests : IDisposable
{
    private readonly string _root = Directory.CreateTempSubdirectory("wiicompiled-wfc-").FullName;
    private readonly RSA _key = RSA.Create(2048);

    private string Installed => Path.Combine(_root, "RetroRewind");

    public void Dispose()
    {
        _key.Dispose();
        Directory.Delete(_root, recursive: true);
    }

    private byte[] Sign()
    {
        var image = new byte[0x150];
        "WWFC/Payload"u8.CopyTo(image);
        BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(0x0C), (uint)image.Length);
        Encoding.ASCII.GetBytes(RetroWfcPayload.PayloadGame(FakeSdk.GameId)).CopyTo(image, 0x138);
        _key.SignData(image.AsSpan(0x110), HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1).CopyTo(image.AsSpan(0x10));
        return image;
    }

    private async Task InstallAsync(byte[] payload)
    {
        var (sdk, data, sd) = (Path.Combine(_root, "sdk"), Path.Combine(_root, "DATA"), Path.Combine(_root, "sd"));
        FakeSdk.WriteSdk(sdk);
        FakeSdk.WriteGame(data);
        FakeSdk.WriteRetroRewind(sd);
        var file = Path.Combine(_root, "payload.bin");
        File.WriteAllBytes(file, payload);
        var fake = new FakeSdk();
        var pack = await RetroRewindPack.ResolveAsync(fake.Tools, sdk, data, Path.Combine(sd, "RetroRewind6"),
            Path.Combine(_root, "pack.json"), null, default);
        await fake.Tools.Build(new BuildRequest(data, Installed) { Sdk = sdk, Mod = pack.Description, Payload = file },
            new Progress<BuildProgress>(), default);
    }

    private Task<string> PrepareAsync(DownloadPayload download, CancellationToken ct = default) =>
        new RetroWfc(new RecordingReporter()) { Download = download, SigningKey = _key.ExportParameters(false) }
            .PrepareAsync(FakeSdk.GameId, Installed, Path.Combine(_root, "scratch"), ct);

    private static DownloadPayload Offline => (_, _, _) => throw new HttpRequestException("offline");

    [Fact]
    public async Task UsesTheDownload()
    {
        var file = await PrepareAsync((uri, folder, _) =>
        {
            Assert.Equal(RetroWfcPayload.PayloadUri(FakeSdk.GameId), uri);
            FakeSdk.Write(Path.Combine(folder, RetroWfcPayload.PayloadRelativePath(FakeSdk.GameId)), "new");
            return Task.FromResult(new RetroWfcPayloadSnapshot(folder, "", 3));
        });
        Assert.Equal("new", File.ReadAllText(file));
    }

    [Fact]
    public async Task FallsBackToTheInstalledPayload()
    {
        var payload = Sign();
        await InstallAsync(payload);
        Assert.Equal(payload, File.ReadAllBytes(await PrepareAsync(Offline)));
    }

    [Fact]
    public async Task NeverFallsBackToAChangedPayload()
    {
        var payload = Sign();
        payload[^1] ^= 1;
        await InstallAsync(payload);
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => PrepareAsync(Offline));
        Assert.Contains("could not be reused", error.Message);
    }

    [Fact]
    public async Task SaysWhenThereIsNothingToFallBackTo()
    {
        var error = await Assert.ThrowsAsync<InvalidOperationException>(() => PrepareAsync(Offline));
        Assert.Contains("unavailable (offline)", error.Message);
        await Assert.ThrowsAsync<InvalidDataException>(() => PrepareAsync((_, _, _) => throw new InvalidDataException("not signed")));
    }

    [Fact]
    public async Task CancellingIsNotAnOfflineService()
    {
        using var stop = new CancellationTokenSource();
        await InstallAsync(Sign());
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => PrepareAsync((_, _, ct) =>
        {
            stop.Cancel();
            throw new OperationCanceledException(ct);
        }, stop.Token));
    }
}
