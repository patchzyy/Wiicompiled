using System.Buffers.Binary;
using System.Security.Cryptography;
using System.Text;
using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.Loading;
using Translator.Core.Mods.Mkwii;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Kamek;
using PayloadFiles = WiiCompiled.Setup.Common.RetroWfcPayload;

namespace Translator.Tests;

public sealed class RegionalRetroRewindTests
{
    [Theory]
    [InlineData("mkwii", "RMCP01")]
    [InlineData("mkwii-ntsc-u", "RMCE01")]
    [InlineData("mkwii-ntsc-j", "RMCJ01")]
    public void AutomaticProjectsKeepTheRegionalRuntimeBindings(string directory, string gameId)
    {
        var root = ProjectPathsForTests.FindRepositoryRoot();
        var game = Path.Combine(root, "runtime", "src", "games", "RMC");
        var fixes = MapFixes.Read(Path.Combine(game, gameId + "-0", MapFixes.FileName));
        var retail = FunctionMap.Load(Path.Combine(root, "projects", directory, "MAP.txt"));
        var names = new HashSet<string>(StringComparer.Ordinal);
        foreach (var fix in fixes)
        {
            Assert.NotNull(fix.Name);
            Assert.True(names.Add(fix.Name), fix.Name);
            Assert.Equal(fix.Address, Assert.Single(retail.AddressesOf(fix.Name)));
        }

        // these come from the shared sdk matcher or an offset from a matched function
        string[] shared = ["IOS_Open+0x4", "OSReceiveMessage", "OSSendMessage"];
        var required = Directory.EnumerateFiles(game)
            .Where(path => Path.GetExtension(path) is ".h" or ".cpp")
            .SelectMany(path => RuntimeNativeIndexBuilder.GuestNamesIn(File.ReadAllText(path)))
            .Except(shared);
        Assert.Contains(RetroWfcBootstrapSuppressor.HookedFunction, names);
        Assert.Contains("DVDConvertPathToEntrynum", names);
        Assert.Empty(required.Except(names));
    }

    [Theory]
    [InlineData("mkwii", "RMCP01", "P", 0x800ED6E8u, 0x80399180u, 0x80601C60u, 0x4BD977A4u)]
    [InlineData("mkwii-ntsc-u", "RMCE01", "E", 0x800ED648u, 0x80394E00u, 0x805DD380u, 0x4BDB7D04u)]
    [InlineData("mkwii-ntsc-j", "RMCJ01", "J", 0x800ED608u, 0x80398B00u, 0x806013D4u, 0x4BD979B0u)]
    public void RetailProfileUsesMatchingRegionAndSuppressesItsBootstrap(
        string directory, string gameId, string region, uint hook, uint stackTop, uint integritySite, uint expectedBranch)
    {
        var root = ProjectPathsForTests.FindRepositoryRoot();
        var project = TranslationProjectConfig.Parse(Path.Combine(root, "projects", directory, "recomp.yml"));
        var profile = project.Profiles["retro-rewind"];
        Assert.Equal(gameId, project.Identity.GameId);
        Assert.Equal(region, profile.Region);
        Assert.Equal(PayloadFiles.PayloadUri(gameId), profile.RetroWfcPayload);
        var map = FunctionMap.Load(project.FunctionMapPath);
        var bootstrapAddress = Assert.Single(map.AddressesOf(RetroWfcBootstrapSuppressor.HookedFunction));
        Assert.Equal(hook, bootstrapAddress);

        // The pack checks the static branch bytes at Page::IncrementDuration + 0x18.
        // Its hook is module offset 0x124. A PAL link base in an NTSC profile translates
        // successfully but fails this check at boot, so pin the actual expected opcode.
        Assert.Equal(expectedBranch, KamekPpcEncoding.EncodeBranch(
            integritySite, RetroRewindRegionPatches.ModuleLinkBase(stackTop) + 0x124u, link: false));

        // A combined pack has a different absolute hook in each regional chunk.
        // Selecting a region and suppressing a PAL hook in it must not succeed.
        var bootstrap = new KamekCommand(0, 0, KamekCommandId.Branch, true, hook, [0x100u]);
        var chunk = new KamekChunk(0, 0, 0, 4, 0, 0, 4, new byte[4], [bootstrap]);
        Assert.Empty(RetroWfcBootstrapSuppressor.Suppress(chunk, bootstrapAddress).Commands);
        if (region != "P")
            Assert.Throws<InvalidDataException>(() => RetroWfcBootstrapSuppressor.Suppress(chunk, 0x800ED6E8u));
    }

    [Theory]
    [InlineData("RMCP01")]
    [InlineData("RMCE01")]
    [InlineData("RMCJ01")]
    public void StagedPayloadRequiresValidSignatureAndMatchingGame(string gameId)
    {
        var root = Path.Combine(Path.GetTempPath(), $"retro-region-{Guid.NewGuid():N}");
        try
        {
            var path = Path.Combine(root, PayloadFiles.PayloadRelativePath(gameId));
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            using var rsa = RSA.Create(2048);
            var key = rsa.ExportParameters(false);
            var image = new byte[0x150];
            "WWFC/Payload"u8.CopyTo(image);
            BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(0x0C), (uint)image.Length);
            Encoding.ASCII.GetBytes(PayloadFiles.PayloadGame(gameId)).CopyTo(image, 0x138);
            Sign();
            Assert.Equal(path, PayloadFiles.ResolveRetroWfcPayloadFile(root, gameId, key));

            image[^1] ^= 1;
            File.WriteAllBytes(path, image);
            Assert.Throws<InvalidDataException>(() => PayloadFiles.ResolveRetroWfcPayloadFile(root, gameId, key));

            // Even a correctly signed payload renamed to this region's filename is rejected.
            Encoding.ASCII.GetBytes(gameId == "RMCP01" ? "RMCED00" : "RMCPD00").CopyTo(image, 0x138);
            Sign();
            Assert.Throws<InvalidDataException>(() => PayloadFiles.ResolveRetroWfcPayloadFile(root, gameId, key));

            void Sign()
            {
                rsa.SignData(image.AsSpan(0x110), HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1)
                    .CopyTo(image.AsSpan(0x10));
                File.WriteAllBytes(path, image);
            }
        }
        finally { if (Directory.Exists(root)) Directory.Delete(root, true); }
    }

    [Theory]
    [InlineData("https://rwfc.net/api/wfc/payload?g=RMCED00")]
    [InlineData("https://rwfc.net/api/wfc/payload?g=RMCJD00")]
    public void OnlyExactRegionalDownloadEndpointsAreAccepted(string uri)
    {
        PayloadFiles.ValidateRetroWfcPayloadUri(uri);
        Assert.Throws<InvalidDataException>(() => PayloadFiles.ValidateRetroWfcPayloadUri(uri + "&extra=1"));
        Assert.Throws<InvalidDataException>(() => PayloadFiles.ValidateRetroWfcPayloadUri(uri.Replace("https:", "http:")));
    }
}
