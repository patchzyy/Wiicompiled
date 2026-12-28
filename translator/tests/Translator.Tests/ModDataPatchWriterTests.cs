using System.Buffers.Binary;
using Translator.Core.Mods;
using Translator.Core.Parsing.Kamek;

namespace Translator.Tests;

public sealed class ModDataPatchWriterTests
{
    [Fact]
    public void WriteEmitsBinaryBlobsAndStableAssemblyWithoutHexArrays()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-" + Guid.NewGuid().ToString("N"));
        try
        {
            var cppPath = Path.Combine(root, "cpp", "mod_data_patches.cpp");
            var moduleImage = Enumerable.Range(0, 257).Select(i => (byte)(i * 37)).ToArray();
            var digest = Enumerable.Range(0, 20).Select(i => (byte)(0xA0 + i)).ToArray();

            Write(cppPath, moduleImage, digest);

            var blobRoot = Path.Combine(root, "cpp", "mod_data_patches_blobs");
            Assert.Equal(moduleImage, File.ReadAllBytes(Path.Combine(blobRoot, "module_image.bin")));
            Assert.Equal(digest, File.ReadAllBytes(Path.Combine(blobRoot, "kamek_code_sha1.bin")));

            var cpp = File.ReadAllText(cppPath);
            Assert.Contains("extern const uint8_t kModuleImage[];", cpp, StringComparison.Ordinal);
            Assert.Contains("Memory::GetPointer(kModuleGuestBase, kModuleImageSize), kModuleImage, kModuleImageSize", cpp, StringComparison.Ordinal);
            Assert.DoesNotContain("alignas(16) const uint8_t", cpp, StringComparison.Ordinal);
            Assert.DoesNotContain("0x00, 0x25,", cpp, StringComparison.Ordinal);

            var assemblyPath = Path.Combine(root, "cpp", "mod_data_patches_blobs.S");
            var assembly = File.ReadAllText(assemblyPath);
            Assert.Contains(".globl kModuleImage", assembly, StringComparison.Ordinal);
            Assert.Contains(".globl _kModuleImage", assembly, StringComparison.Ordinal);
            Assert.Contains(".globl kKamekCodeSha1Digest", assembly, StringComparison.Ordinal);
            Assert.Contains(".globl _kKamekCodeSha1Digest", assembly, StringComparison.Ordinal);
            Assert.Contains("#if defined(__ELF__)", assembly, StringComparison.Ordinal);
            Assert.Contains("#elif defined(__APPLE__)", assembly, StringComparison.Ordinal);
            Assert.Contains(".incbin", assembly, StringComparison.Ordinal);

            var timestamps = new[] { cppPath, assemblyPath }
                .Concat(Directory.GetFiles(blobRoot, "*.bin"))
                .ToDictionary(path => path, File.GetLastWriteTimeUtc);
            Write(cppPath, moduleImage, digest);
            foreach (var (path, timestamp) in timestamps)
            {
                Assert.Equal(timestamp, File.GetLastWriteTimeUtc(path));
            }
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    [Fact]
    public void WritePrunesOptionalDigestWhenItDisappears()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-" + Guid.NewGuid().ToString("N"));
        try
        {
            var cppPath = Path.Combine(root, "mod_data_patches.cpp");
            Write(cppPath, [1, 2, 3, 4], new byte[20]);
            Write(cppPath, [1, 2, 3, 4], null);

            var blobRoot = Path.Combine(root, "mod_data_patches_blobs");
            Assert.Equal(["module_image.bin"], Directory.GetFiles(blobRoot, "*.bin").Select(Path.GetFileName).ToArray());
            var assembly = File.ReadAllText(Path.Combine(root, "mod_data_patches_blobs.S"));
            Assert.DoesNotContain("kKamekCodeSha1Digest", assembly, StringComparison.Ordinal);
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    [Fact]
    public void WriteCanReferencePublishedBlobsFromTransactionalStaging()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-" + Guid.NewGuid().ToString("N"));
        try
        {
            var stagingCpp = Path.Combine(root, ".staging", "cpp", "mod_data_patches.cpp");
            var publishedBlobs = Path.Combine(root, "published", "cpp", "mod_data_patches_blobs");
            Write(stagingCpp, [1, 2, 3, 4], null, publishedBlobDirectory: publishedBlobs);

            var assembly = File.ReadAllText(Path.Combine(root, ".staging", "cpp", "mod_data_patches_blobs.S"));
            var expected = Path.GetFullPath(Path.Combine(publishedBlobs, "module_image.bin")).Replace('\\', '/');
            Assert.Contains($".incbin \"{expected}\"", assembly, StringComparison.Ordinal);
            Assert.DoesNotContain(".staging", assembly, StringComparison.OrdinalIgnoreCase);
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    [Fact]
    public void WriteChangesAssemblyWhenSameSizeBlobContentChanges()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-" + Guid.NewGuid().ToString("N"));
        try
        {
            var cppPath = Path.Combine(root, "mod_data_patches.cpp");
            Write(cppPath, [1, 2, 3, 4], null);
            var assemblyPath = Path.Combine(root, "mod_data_patches_blobs.S");
            var before = File.ReadAllText(assemblyPath);

            Write(cppPath, [1, 2, 3, 5], null);
            var after = File.ReadAllText(assemblyPath);

            Assert.NotEqual(before, after);
            Assert.Contains("sha256=", after, StringComparison.Ordinal);
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    [Fact]
    public void WritePreservesCommandStreamOrderForOverlappingExecutablePatches()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-order-" + Guid.NewGuid().ToString("N"));
        try
        {
            var baseDir = Path.Combine(root, "base");
            var overlayOutDir = Path.Combine(root, "overlay");
            var cppPath = Path.Combine(root, "cpp", "mod_data_patches.cpp");
            Directory.CreateDirectory(baseDir);
            Directory.CreateDirectory(overlayOutDir);

            var baseImage = new byte[0x10];
            File.WriteAllBytes(Path.Combine(baseDir, "base_text.bin"), baseImage);

            const uint moduleBase = 0x81200000u;
            var chunk = new KamekChunk(
                0,
                0,
                0,
                0x10,
                0,
                0,
                0x30,
                new byte[0x10],
                [
                    // Earlier Write16 at +2 must be overwritten by the later Write32 at +0.
                    new KamekCommand(0, 0, KamekCommandId.Write16, true, 0x80001006u, [0x7530u]),
                    new KamekCommand(4, 0, KamekCommandId.Write32, true, 0x80001004u, [0x7C601B78u])
                ]);

            var manifest = new BaseManifest(
                "test",
                1,
                "RMCP01",
                "P",
                "hash",
                0,
                [
                    new BaseSectionMetadata(".text", "main.dol", 0x80001000u, 0x80001010u, true, false, "base_text.bin", 0)
                ],
                [
                    new BaseFunctionRangeMetadata(0x80001000u, 0x80001010u, "func_80001000", ".text", 0, "test", ["Executable"])
                ],
                "ranges.json");

            var plan = KamekPatchPlanner.Build(chunk, manifest, moduleBase);
            var overlayResult = OverlayFunctionBuilder.BuildAndWrite(chunk, manifest, plan, baseDir, overlayOutDir);
            var overlay = Assert.Single(overlayResult.OverlayFunctions);
            var overlayImage = File.ReadAllBytes(Path.Combine(overlayOutDir, "overlay_images", overlay.ImageFile));

            ModDataPatchWriter.Write(
                cppPath,
                plan,
                0x803992E0u,
                manifest,
                [],
                new byte[0x10],
                null,
                null,
                0x10u,
                0x40u,
                moduleBase,
                moduleBase,
                false);

            var cpp = File.ReadAllText(cppPath);
            var applyStart = cpp.IndexOf("void ApplyExecutableBasePatches() {", StringComparison.Ordinal);
            Assert.True(applyStart >= 0, "Expected ApplyExecutableBasePatches() in emitted C++.");
            var applyEnd = cpp.IndexOf('}', applyStart);
            var applyBody = cpp[applyStart..applyEnd];

            var write16Index = applyBody.IndexOf("PatchGuestU16(0x80001006u, 0x7530u);", StringComparison.Ordinal);
            var write32Index = applyBody.IndexOf("PatchGuestU32(0x80001004u, 0x7C601B78u);", StringComparison.Ordinal);
            Assert.True(write16Index >= 0, "Expected PatchGuestU16 call in ApplyExecutableBasePatches().");
            Assert.True(write32Index >= 0, "Expected PatchGuestU32 call in ApplyExecutableBasePatches().");
            Assert.True(write16Index < write32Index, "Expected Write16 at +2 to be emitted before Write32 at +0.");

            var simulatedGuest = new byte[0x10];
            foreach (var line in applyBody.Split('\n'))
            {
                if (line.Contains("PatchGuestU16(0x80001006u, 0x7530u);", StringComparison.Ordinal))
                {
                    BinaryPrimitives.WriteUInt16BigEndian(simulatedGuest.AsSpan(6, 2), (ushort)0x7530u);
                }
                else if (line.Contains("PatchGuestU32(0x80001004u, 0x7C601B78u);", StringComparison.Ordinal))
                {
                    BinaryPrimitives.WriteUInt32BigEndian(simulatedGuest.AsSpan(4, 4), 0x7C601B78u);
                }
            }

            Assert.Equal(overlayImage, simulatedGuest);
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    [Fact]
    public void WritePreservesCommandStreamOrderForDataPatches()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkw-mod-data-order-" + Guid.NewGuid().ToString("N"));
        try
        {
            const uint moduleBase = 0x81200000u;
            var chunk = new KamekChunk(0, 0, 0, 0x10, 0, 0, 0x30, new byte[0x10],
            [
                new KamekCommand(0, 0, KamekCommandId.Write16, true, 0x80001006u, [0x7530u]),
                new KamekCommand(4, 0, KamekCommandId.Write32, true, 0x80001004u, [0x7C601B78u]),
                new KamekCommand(8, 0, KamekCommandId.Write8, true, 0x80001005u, [0x11u]),
                new KamekCommand(12, 0, KamekCommandId.CondWrite32, true, 0x80001004u, [0x12345678u, 0x7C111B78u]),
                new KamekCommand(16, 0, KamekCommandId.Write32, true, 0x80001004u, [0xCAFEBABEu])
            ]);
            var manifest = new BaseManifest("test", 1, "RMCP01", "P", "hash", 0,
                [new BaseSectionMetadata(".data", "main.dol", 0x80001000u, 0x80001010u, false, false, null, 0)],
                [], "ranges.json");
            var plan = KamekPatchPlanner.Build(chunk, manifest, moduleBase);
            var cppPath = Path.Combine(root, "mod_data_patches.cpp");

            ModDataPatchWriter.Write(cppPath, plan, 0x803992E0u, manifest, [], new byte[0x10], null, null,
                0x10u, 0x40u, moduleBase, moduleBase, false);

            var cpp = File.ReadAllText(cppPath);
            var offsets = new[]
            {
                "    Memory::Write16(0x80001006u, 0x7530u);",
                "    Memory::Write32(0x80001004u, 0x7C601B78u);",
                "    Memory::Write8(0x80001005u, 0x11u);",
                "    if (Memory::Read32(0x80001004u) == 0x7C111B78u) {",
                "    Memory::Write32(0x80001004u, 0xCAFEBABEu);"
            }.Select(line => cpp.IndexOf(line, StringComparison.Ordinal)).ToArray();
            Assert.All(offsets, offset => Assert.True(offset >= 0));
            Assert.Equal(offsets.Order(), offsets);
        }
        finally
        {
            if (Directory.Exists(root))
            {
                Directory.Delete(root, recursive: true);
            }
        }
    }

    private static void Write(
        string path,
        byte[] moduleImage,
        byte[]? digest,
        string? publishedBlobDirectory = null)
    {
        var plan = new KamekPatchPlan { ModuleGuestBase = 0x81700000u, Classifications = [] };
        var manifest = new BaseManifest("test", 1, "RMCP01", "P", "hash", 0, [], [], "ranges.json");
        ModDataPatchWriter.Write(
            path,
            plan,
            0x803992E0u,
            manifest,
            [],
            moduleImage,
            digest,
            null,
            (uint)moduleImage.Length,
            0x40u,
            0x81700000u,
            0x81700000u,
            false,
            publishedBlobDirectory: publishedBlobDirectory);
    }
}
